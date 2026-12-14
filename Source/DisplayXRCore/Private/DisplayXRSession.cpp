// Copyright 2025-2026, DisplayXR contributors
// SPDX-License-Identifier: Apache-2.0

#include "DisplayXRSession.h"
#include "DisplayXRControllers.h"

#if PLATFORM_WINDOWS
#include "Windows/AllowWindowsPlatformTypes.h"
#include <windows.h>
#include "Windows/HideWindowsPlatformTypes.h"
#elif PLATFORM_MAC || PLATFORM_LINUX
#include <dlfcn.h>
#endif

#include "DisplayXRPlatform.h"
#include "DisplayXREvents.h"
#include "Native/dxr_pose_math.h"
#include "Dom/JsonObject.h"
#include "Serialization/JsonReader.h"
#include "Serialization/JsonSerializer.h"
#include "Misc/FileHelper.h"
#include "Misc/Paths.h"
#include "HAL/IConsoleManager.h"
#include "Async/Async.h"
#include "Misc/App.h"

DEFINE_LOG_CATEGORY_STATIC(LogDisplayXRSession, Log, All);

// Controller / stylus pose mapping - see Docs/DisplayXR/ControllerInput.md.
static TAutoConsoleVariable<int32> CVarDisplayXRControllersRigMapping(
	TEXT("DisplayXR.Controllers.RigMapping"),
	0,
	TEXT("How controller and stylus poses are mapped before they reach Unreal.\n")
	TEXT("0 (default): as located. The runtime owns the mapping: a glass-registered device (a stylus on a RIG_LOCAL_PHYSICAL origin) comes back already in the rig frame the views are in, and a display-relative controller (RIG_LOCAL) on the rig's display plane, metric.\n")
	TEXT("1: also scale the located pose about the rig's display plane by the rig's gain (the hand-joint mapping). Only for a display-relative device on a runtime that does not register it to the glass; on one that does, this scales a stylus twice."),
	ECVF_Default);

FDisplayXRSession::FDisplayXRSession()
	: Controllers(MakeUnique<FDisplayXRControllers>())
{
	FMemory::Memzero(TunablesBuffer, sizeof(TunablesBuffer));
	TunablesBuffer[0].IpdFactor = 1.0f;
	TunablesBuffer[0].ParallaxFactor = 1.0f;
	TunablesBuffer[0].PerspectiveFactor = 1.0f;
	TunablesBuffer[0].NearZ = 0.1f;
	TunablesBuffer[0].FarZ = 10000.0f;
	TunablesBuffer[1] = TunablesBuffer[0];

	// Default view config: 2D mode (1x1 tiles, full scale)
	ViewConfigBuffer[0] = FDisplayXRViewConfig();
	ViewConfigBuffer[1] = FDisplayXRViewConfig();
}

FDisplayXRSession::~FDisplayXRSession()
{
	if (bActive)
	{
		Shutdown();
	}
}

// =============================================================================
// Initialization
// =============================================================================

bool FDisplayXRSession::Initialize()
{
	if (bActive)
	{
		return true;
	}

	if (!LoadOpenXRLoader())
	{
		return false;
	}

	if (!CreateInstance())
	{
		UnloadOpenXRLoader();
		return false;
	}

	QueryDisplayInfo();

	// Initialize view config.
	// displayPixelWidth/Height from XR_DXR_display_info SHOULD be the physical
	// resolution (3840x2160), but some runtimes report DPI-scaled logical pixels.
	// If session creates successfully, QueryRenderingModes will override with
	// accurate dimensions from viewWidthPixels/viewScaleX.
	// Until then, a 2x1 / 0.5x0.5 placeholder. QueryRenderingModes replaces it
	// with the mode the runtime reports ACTIVE, which may be 2D (ADR-065).
	{
		const int32 WriteIdx = 1 - ViewConfigReadIndex.Load();
		FDisplayXRViewConfig& VC = ViewConfigBuffer[WriteIdx];
		VC.DisplayPixelW = DisplayInfo.DisplayPixelWidth > 0 ? DisplayInfo.DisplayPixelWidth : 3840;
		VC.DisplayPixelH = DisplayInfo.DisplayPixelHeight > 0 ? DisplayInfo.DisplayPixelHeight : 2160;
		// Default to 3D mode layout
		VC.TileColumns = 2;
		VC.TileRows = 1;
		VC.ScaleX = 0.5f;
		VC.ScaleY = 0.5f;
		ViewConfigReadIndex.Store(WriteIdx);

		UE_LOG(LogDisplayXRSession, Log, TEXT("DisplayXR Session: ViewConfig initialized — %dx%d tiles, scale %.2fx%.2f, display %dx%d px"),
			VC.TileColumns, VC.TileRows, VC.ScaleX, VC.ScaleY, VC.DisplayPixelW, VC.DisplayPixelH);
	}

#if PLATFORM_WINDOWS
	// Do NOT create a bare (graphics-less) session here. The runtime pays its
	// expensive init (compositor, display processor, eye-tracking pipeline) at
	// xrCreateSession, and a bare session would have to be destroyed and
	// recreated once the game window exists (CreateSessionWithGraphics) —
	// paying that init twice and risking a 3D→2D→3D display flap. The session
	// is created once, with the D3D12 + HWND binding, from the compositor at
	// first viewport draw.
	UE_LOG(LogDisplayXRSession, Log, TEXT("DisplayXR Session: Session creation deferred to first viewport (graphics binding)"));
#else
	// Mac/Linux: the D3D12 compositor path never runs (CreateRuntimeQueue fails),
	// so this bare session is the only session path on these platforms.
	if (!CreateSession())
	{
		UE_LOG(LogDisplayXRSession, Warning, TEXT("DisplayXR Session: Session creation failed, will retry"));
	}
#endif

	bActive = true;
	UE_LOG(LogDisplayXRSession, Log, TEXT("DisplayXR Session: Initialized"));
	return true;
}

void FDisplayXRSession::DestroySession()
{
	// Destroy in REVERSE creation order: spaces are children of the session, so
	// the session must outlive them. xrDestroySession frees all child spaces, so
	// destroying the session FIRST and then calling xrDestroySpace(ViewSpace)
	// dereferences a freed handle inside the runtime → EXCEPTION_ACCESS_VIOLATION
	// on close (DisplayXRClient frame, DisplayXRSession.cpp:123). Space → session
	// → instance is the correct teardown order.
	// Hand trackers and the action spaces are session children too: they go first.
	DestroyHandTrackers();
	Controllers->OnSessionDestroying();

	if (ViewSpace != XR_NULL_HANDLE)
	{
		PFN_xrDestroySpace xrDestroySpaceFunc = nullptr;
		xrGetInstanceProcAddrFunc(Instance, "xrDestroySpace",
			(PFN_xrVoidFunction*)&xrDestroySpaceFunc);
		if (xrDestroySpaceFunc)
		{
			xrDestroySpaceFunc(ViewSpace);
		}
		ViewSpace = XR_NULL_HANDLE;
	}

	if (Session != XR_NULL_HANDLE)
	{
		// A running session is ended (when its state allows) before it is
		// destroyed, never waited on.
		EndRunningSessionBeforeDestroy();

		PFN_xrDestroySession xrDestroySessionFunc = nullptr;
		xrGetInstanceProcAddrFunc(Instance, "xrDestroySession",
			(PFN_xrVoidFunction*)&xrDestroySessionFunc);
		if (xrDestroySessionFunc)
		{
			xrDestroySessionFunc(Session);
		}
		Session = XR_NULL_HANDLE;
	}
	SessionState.Store(XR_SESSION_STATE_UNKNOWN);

	// Per-session state: the next session reports its own mode list at begin.
	{
		FScopeLock Lock(&RenderingModeLock);
		RenderingModes.Reset();
	}
	// A request still pending at the teardown has no session to answer it.
	PendingModeRequest.Store(-1);
}

void FDisplayXRSession::Shutdown()
{
	// An instance recreate still running (BeginInstanceRecreate) holds no
	// reference to this object, but it is inside the runtime. Wait for it a
	// little; if it is still running, keep the runtime loaded rather than
	// unload it under that call (the process is going away).
	if (InstanceRecreate.IsValid())
	{
		if (InstanceRecreate.WaitFor(FTimespan::FromSeconds(3.0)))
		{
			const FCreatedInstance Created = InstanceRecreate.Consume();
			PFN_xrDestroyInstance xrDestroyInstanceFunc = nullptr;
			if (Created.Instance != XR_NULL_HANDLE && xrGetInstanceProcAddrFunc)
			{
				xrGetInstanceProcAddrFunc(Created.Instance, "xrDestroyInstance", (PFN_xrVoidFunction*)&xrDestroyInstanceFunc);
			}
			if (xrDestroyInstanceFunc)
			{
				xrDestroyInstanceFunc(Created.Instance);
			}
		}
		else
		{
			UE_LOG(LogDisplayXRSession, Warning,
				TEXT("DisplayXR Session: a new runtime instance is still being created at shutdown; the runtime stays loaded"));
			InstanceRecreate.Reset();
			LoaderHandle = nullptr;
		}
	}

	// Runtime already unloaded (a failed Initialize): nothing can be called
	// into it, so only forget the handles (#98).
	if (!xrGetInstanceProcAddrFunc)
	{
		ViewSpace = XR_NULL_HANDLE;
		Session = XR_NULL_HANDLE;
		Instance = XR_NULL_HANDLE;
		UnloadOpenXRLoader();
		bActive = false;
		bSessionRunning.Store(false);
		return;
	}

	DestroySession();

	if (Instance != XR_NULL_HANDLE)
	{
		// The action set is an instance child.
		Controllers->OnInstanceDestroying();

		PFN_xrDestroyInstance xrDestroyInstanceFunc = nullptr;
		xrGetInstanceProcAddrFunc(Instance, "xrDestroyInstance",
			(PFN_xrVoidFunction*)&xrDestroyInstanceFunc);
		if (xrDestroyInstanceFunc)
		{
			xrDestroyInstanceFunc(Instance);
		}
		Instance = XR_NULL_HANDLE;
	}

	UnloadOpenXRLoader();
	bActive = false;
	bSessionRunning.Store(false);
	UE_LOG(LogDisplayXRSession, Log, TEXT("DisplayXR Session: Shut down"));
}

void FDisplayXRSession::EndRunningSessionBeforeDestroy()
{
	if (Session == XR_NULL_HANDLE || !bSessionRunning.Load() || !xrGetInstanceProcAddrFunc)
	{
		bSessionRunning.Store(false);
		return;
	}

	if (SessionState.Load() != XR_SESSION_STATE_STOPPING)
	{
		// xrEndSession is only valid in STOPPING. Ask the runtime to go there,
		// then read whatever it has already queued — one non-blocking drain,
		// no wait: teardown runs on the game thread.
		PFN_xrRequestExitSession xrRequestExitSessionFunc = nullptr;
		xrGetInstanceProcAddrFunc(Instance, "xrRequestExitSession",
			(PFN_xrVoidFunction*)&xrRequestExitSessionFunc);
		if (xrRequestExitSessionFunc && XR_SUCCEEDED(xrRequestExitSessionFunc(Session)))
		{
			if (!xrPollEventFunc)
			{
				xrGetInstanceProcAddrFunc(Instance, "xrPollEvent", (PFN_xrVoidFunction*)&xrPollEventFunc);
			}
			if (xrPollEventFunc)
			{
				// == XR_SUCCESS, not XR_SUCCEEDED: XR_EVENT_UNAVAILABLE is a
				// positive code (see PumpEvents).
				XrEventDataBuffer EventData = {XR_TYPE_EVENT_DATA_BUFFER};
				while (xrPollEventFunc(Instance, &EventData) == XR_SUCCESS)
				{
					if (EventData.type == XR_TYPE_EVENT_DATA_SESSION_STATE_CHANGED)
					{
						SessionState.Store(((XrEventDataSessionStateChanged*)&EventData)->state);
					}
					EventData = {XR_TYPE_EVENT_DATA_BUFFER};
				}
			}
		}
	}

	if (SessionState.Load() == XR_SESSION_STATE_STOPPING)
	{
		if (!xrEndSessionFunc)
		{
			xrGetInstanceProcAddrFunc(Instance, "xrEndSession", (PFN_xrVoidFunction*)&xrEndSessionFunc);
		}
		if (xrEndSessionFunc)
		{
			const XrResult EndResult = xrEndSessionFunc(Session);
			UE_LOG(LogDisplayXRSession, Log, TEXT("DisplayXR Session: session ended before destroy (%d)"), (int)EndResult);
		}
	}
	else
	{
		UE_LOG(LogDisplayXRSession, Log,
			TEXT("DisplayXR Session: running session not STOPPING (state %d) at teardown — destroyed without xrEndSession"),
			(int)SessionState.Load());
	}
	bSessionRunning.Store(false);
}

// =============================================================================
// OpenXR loader
// =============================================================================

namespace
{
	// Loader <-> runtime negotiation structs, declared once for every platform.
	// Layout mirrors openxr/openxr_loader_negotiation.h (XrNegotiateLoaderInfo,
	// XrNegotiateRuntimeRequest), which the plugin does not include. The
	// *ApiVersion fields are XrVersion (uint64_t): declaring them 32-bit
	// shrinks both structs from 40 to 32 bytes on 64-bit targets and the
	// runtime then reads getInstanceProcAddr / maxApiVersion at the wrong
	// offsets (#76). structType is XrLoaderInterfaceStructs (an enum) upstream;
	// uint32_t has the same size and alignment.
	struct FDxrNegotiateLoaderInfo
	{
		uint32_t structType;       // XR_LOADER_INTERFACE_STRUCT_LOADER_INFO = 1
		uint32_t structVersion;
		size_t structSize;
		uint32_t minInterfaceVersion;
		uint32_t maxInterfaceVersion;
		XrVersion minApiVersion;
		XrVersion maxApiVersion;
	};
	struct FDxrNegotiateRuntimeRequest
	{
		uint32_t structType;       // XR_LOADER_INTERFACE_STRUCT_RUNTIME_REQUEST = 3
		uint32_t structVersion;
		size_t structSize;
		uint32_t runtimeInterfaceVersion;
		XrVersion runtimeApiVersion;
		PFN_xrGetInstanceProcAddr getInstanceProcAddr;
	};
	static_assert(sizeof(XrVersion) == sizeof(uint64_t), "XrVersion must be 64-bit");

	typedef XrResult(XRAPI_PTR* PFN_DxrNegotiateLoaderRuntimeInterface)(
		const FDxrNegotiateLoaderInfo* loaderInfo, FDxrNegotiateRuntimeRequest* runtimeRequest);
}

bool FDisplayXRSession::LoadOpenXRLoader()
{
#if PLATFORM_WINDOWS
	// --- Strategy: load the DisplayXR runtime DLL directly via negotiate ---
	// This gives us the in-process compositor (weaving happens in our process)
	// rather than going through openxr_loader.dll → DisplayXRClient.dll (IPC).

	// Step 1: Find runtime DLL path from manifest JSON
	FString RuntimeDllPath;
	{
		// Try XR_RUNTIME_JSON env var first
		FString RuntimeJsonPath = FPlatformMisc::GetEnvironmentVariable(TEXT("XR_RUNTIME_JSON"));

		// Fallback: registry ActiveRuntime (direct Win32 API for reliability)
		if (RuntimeJsonPath.IsEmpty())
		{
			HKEY hKey = nullptr;
			if (RegOpenKeyExW(HKEY_LOCAL_MACHINE, L"SOFTWARE\\Khronos\\OpenXR\\1",
				0, KEY_READ, &hKey) == ERROR_SUCCESS)
			{
				WCHAR Buffer[1024] = {};
				DWORD BufferSize = sizeof(Buffer) - sizeof(WCHAR);
				DWORD Type = 0;
				if (RegQueryValueExW(hKey, L"ActiveRuntime", nullptr, &Type, (LPBYTE)Buffer, &BufferSize) == ERROR_SUCCESS
					&& Type == REG_SZ)
				{
					RuntimeJsonPath = FString(Buffer);
				}
				RegCloseKey(hKey);
			}
		}

		if (!RuntimeJsonPath.IsEmpty())
		{
			UE_LOG(LogDisplayXRSession, Log, TEXT("DisplayXR Session: Runtime JSON: %s"), *RuntimeJsonPath);

			FString JsonContent;
			if (FFileHelper::LoadFileToString(JsonContent, *RuntimeJsonPath))
			{
				TSharedPtr<FJsonObject> JsonRoot;
				TSharedRef<TJsonReader<>> Reader = TJsonReaderFactory<>::Create(JsonContent);
				if (FJsonSerializer::Deserialize(Reader, JsonRoot) && JsonRoot.IsValid())
				{
					const TSharedPtr<FJsonObject>* RuntimeObj;
					if (JsonRoot->TryGetObjectField(TEXT("runtime"), RuntimeObj))
					{
						FString LibPath;
						if ((*RuntimeObj)->TryGetStringField(TEXT("library_path"), LibPath))
						{
							// library_path may be relative to the JSON file's directory
							if (FPaths::IsRelative(LibPath))
							{
								RuntimeDllPath = FPaths::GetPath(RuntimeJsonPath) / LibPath;
							}
							else
							{
								RuntimeDllPath = LibPath;
							}
							FPaths::NormalizeFilename(RuntimeDllPath);
						}
					}
				}
			}
		}
	}

	// Step 2: Try loading runtime DLL directly and negotiating.
	//
	// The runtime DLL imports sibling DLLs that live next to it in the
	// install's Runtime dir (cjson.dll, pthreadVCE3.dll, …). A host process
	// (e.g. a packaged Unreal game) does NOT have that dir on its loader
	// search path, and Unreal hardens the search via SetDefaultDllDirectories,
	// so a plain LoadLibraryW of the absolute runtime path fails dependency
	// resolution with ERROR_MOD_NOT_FOUND (126) even though the DLL exists.
	//
	// Belt-and-suspenders: (1) preload those siblings by ABSOLUTE path so the
	// runtime DLL's static imports bind to already-loaded modules regardless
	// of any search-path policy, and (2) load the runtime DLL itself with its
	// own directory added to the dependency search (LOAD_LIBRARY_SEARCH_*,
	// the hardening-compatible successor to LOAD_WITH_ALTERED_SEARCH_PATH).
	if (!RuntimeDllPath.IsEmpty())
	{
		const uint32 SearchFlags = LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR | LOAD_LIBRARY_SEARCH_DEFAULT_DIRS;
		const FString RuntimeDir = FPaths::GetPath(RuntimeDllPath);
		static const TCHAR* LocalDeps[] = {
			TEXT("cjson.dll"), TEXT("pthreadVCE3.dll"),
			TEXT("pthreadVC3.dll"), TEXT("SDL2.dll"),
		};
		for (const TCHAR* Dep : LocalDeps)
		{
			const FString DepPath = RuntimeDir / Dep;
			if (FPaths::FileExists(DepPath))
			{
				LoadLibraryExW(*DepPath, nullptr, SearchFlags);
			}
		}
		LoaderHandle = (void*)LoadLibraryExW(*RuntimeDllPath, nullptr, SearchFlags);
		if (LoaderHandle)
		{
			UE_LOG(LogDisplayXRSession, Log, TEXT("DisplayXR Session: Loaded runtime DLL: %s"), *RuntimeDllPath);

			auto NegotiateFunc = reinterpret_cast<PFN_DxrNegotiateLoaderRuntimeInterface>(
				reinterpret_cast<void*>(GetProcAddress((HMODULE)LoaderHandle, "xrNegotiateLoaderRuntimeInterface")));

			if (NegotiateFunc)
			{
				FDxrNegotiateLoaderInfo LoaderInfo = {};
				LoaderInfo.structType = 1; // XR_LOADER_INTERFACE_STRUCT_LOADER_INFO
				LoaderInfo.structVersion = 1;
				LoaderInfo.structSize = sizeof(LoaderInfo);
				LoaderInfo.minInterfaceVersion = 1;
				LoaderInfo.maxInterfaceVersion = 1;
				LoaderInfo.minApiVersion = XR_MAKE_VERSION(1, 0, 0);
				LoaderInfo.maxApiVersion = XR_MAKE_VERSION(1, 1, 0);

				FDxrNegotiateRuntimeRequest RuntimeRequest = {};
				RuntimeRequest.structType = 3; // XR_LOADER_INTERFACE_STRUCT_RUNTIME_REQUEST
				RuntimeRequest.structVersion = 1;
				RuntimeRequest.structSize = sizeof(RuntimeRequest);

				XrResult Result = NegotiateFunc(&LoaderInfo, &RuntimeRequest);
				if (XR_SUCCEEDED(Result) && RuntimeRequest.getInstanceProcAddr)
				{
					xrGetInstanceProcAddrFunc = RuntimeRequest.getInstanceProcAddr;
					UE_LOG(LogDisplayXRSession, Log, TEXT("DisplayXR Session: Got xrGetInstanceProcAddr via negotiate (in-process compositor)"));
					return true;
				}
				else
				{
					UE_LOG(LogDisplayXRSession, Warning, TEXT("DisplayXR Session: Negotiate failed (%d), trying xrGetInstanceProcAddr directly"), (int)Result);
				}
			}

			// Fallback: try direct xrGetInstanceProcAddr export
			xrGetInstanceProcAddrFunc = reinterpret_cast<PFN_xrGetInstanceProcAddr>(
				reinterpret_cast<void*>(GetProcAddress((HMODULE)LoaderHandle, "xrGetInstanceProcAddr")));
			if (xrGetInstanceProcAddrFunc)
			{
				UE_LOG(LogDisplayXRSession, Log, TEXT("DisplayXR Session: Got xrGetInstanceProcAddr directly from runtime DLL"));
				return true;
			}

			// Runtime DLL loaded but no usable entry point — unload and try fallback
			FreeLibrary((HMODULE)LoaderHandle);
			LoaderHandle = nullptr;
		}
		else
		{
			UE_LOG(LogDisplayXRSession, Warning, TEXT("DisplayXR Session: Failed to load runtime DLL: %s"), *RuntimeDllPath);
		}
	}

	// Step 3: Fallback — try loader DLLs (IPC path, less preferred)
	const TCHAR* FallbackPaths[] = {
		TEXT("displayxr_openxr.dll"),
		TEXT("openxr_loader.dll"),
		nullptr
	};

	for (int i = 0; FallbackPaths[i] != nullptr; i++)
	{
		LoaderHandle = (void*)LoadLibraryW(FallbackPaths[i]);
		if (LoaderHandle)
		{
			UE_LOG(LogDisplayXRSession, Log, TEXT("DisplayXR Session: Loaded OpenXR fallback from %s"), FallbackPaths[i]);
			break;
		}
	}

	if (!LoaderHandle)
	{
		UE_LOG(LogDisplayXRSession, Error, TEXT("DisplayXR Session: Failed to load any OpenXR runtime or loader"));
		return false;
	}

	xrGetInstanceProcAddrFunc = reinterpret_cast<PFN_xrGetInstanceProcAddr>(
		reinterpret_cast<void*>(GetProcAddress((HMODULE)LoaderHandle, "xrGetInstanceProcAddr")));

	if (!xrGetInstanceProcAddrFunc)
	{
		UE_LOG(LogDisplayXRSession, Error, TEXT("DisplayXR Session: No xrGetInstanceProcAddr in loader"));
		UnloadOpenXRLoader();
		return false;
	}

#elif PLATFORM_MAC || PLATFORM_LINUX
	const char* LoaderPaths[] = {
		"/usr/local/lib/libopenxr_displayxr.so",
		"libopenxr_loader.dylib",
		"libopenxr_loader.so",
		nullptr
	};

	for (int i = 0; LoaderPaths[i] != nullptr; i++)
	{
		LoaderHandle = dlopen(LoaderPaths[i], RTLD_NOW | RTLD_LOCAL);
		if (LoaderHandle)
		{
			UE_LOG(LogDisplayXRSession, Log, TEXT("DisplayXR Session: Loaded OpenXR from %s"),
				ANSI_TO_TCHAR(LoaderPaths[i]));
			break;
		}
	}

	if (!LoaderHandle)
	{
		UE_LOG(LogDisplayXRSession, Error, TEXT("DisplayXR Session: Failed to load OpenXR loader"));
		return false;
	}

	xrGetInstanceProcAddrFunc = (PFN_xrGetInstanceProcAddr)dlsym(LoaderHandle, "xrGetInstanceProcAddr");
	if (!xrGetInstanceProcAddrFunc)
	{
		// Try the negotiate function for runtime-as-loader pattern
		auto negotiateFunc = (PFN_DxrNegotiateLoaderRuntimeInterface)dlsym(
			LoaderHandle, "xrNegotiateLoaderRuntimeInterface");

		if (!negotiateFunc)
		{
			UE_LOG(LogDisplayXRSession, Error, TEXT("DisplayXR Session: No xrGetInstanceProcAddr in loader"));
			UnloadOpenXRLoader();
			return false;
		}

		FDxrNegotiateLoaderInfo loaderInfo = {};
		loaderInfo.structType = 1;
		loaderInfo.structVersion = 1;
		loaderInfo.structSize = sizeof(loaderInfo);
		loaderInfo.minInterfaceVersion = 1;
		loaderInfo.maxInterfaceVersion = 1;
		loaderInfo.minApiVersion = XR_MAKE_VERSION(1, 0, 0);
		loaderInfo.maxApiVersion = XR_MAKE_VERSION(1, 1, 0);

		FDxrNegotiateRuntimeRequest runtimeRequest = {};
		runtimeRequest.structType = 3;
		runtimeRequest.structVersion = 1;
		runtimeRequest.structSize = sizeof(runtimeRequest);

		XrResult result = negotiateFunc(&loaderInfo, &runtimeRequest);
		if (XR_SUCCEEDED(result) && runtimeRequest.getInstanceProcAddr)
		{
			xrGetInstanceProcAddrFunc = runtimeRequest.getInstanceProcAddr;
			UE_LOG(LogDisplayXRSession, Log, TEXT("DisplayXR Session: Got xrGetInstanceProcAddr via negotiate"));
		}
		else
		{
			UE_LOG(LogDisplayXRSession, Error, TEXT("DisplayXR Session: Negotiate failed"));
			UnloadOpenXRLoader();
			return false;
		}
	}
#else
	UE_LOG(LogDisplayXRSession, Error, TEXT("DisplayXR Session: Platform not supported"));
	return false;
#endif

	return true;
}

void FDisplayXRSession::UnloadOpenXRLoader()
{
	if (LoaderHandle)
	{
#if PLATFORM_WINDOWS
		FreeLibrary((HMODULE)LoaderHandle);
#elif PLATFORM_MAC || PLATFORM_LINUX
		dlclose(LoaderHandle);
#endif
		LoaderHandle = nullptr;
	}
	xrGetInstanceProcAddrFunc = nullptr;
	xrLocateViewsFunc = nullptr;
}

// =============================================================================
// Instance + Session
// =============================================================================

bool FDisplayXRSession::IsInstanceExtensionSupported(PFN_xrGetInstanceProcAddr GetProcAddr, const char* Name)
{
	return GetInstanceExtensionVersion(GetProcAddr, Name) != 0;
}

uint32 FDisplayXRSession::GetInstanceExtensionVersion(PFN_xrGetInstanceProcAddr GetProcAddr, const char* Name)
{
	PFN_xrEnumerateInstanceExtensionProperties EnumFunc = nullptr;
	GetProcAddr(XR_NULL_HANDLE, "xrEnumerateInstanceExtensionProperties",
		(PFN_xrVoidFunction*)&EnumFunc);
	if (!EnumFunc)
	{
		return 0;
	}

	uint32_t Count = 0;
	if (!XR_SUCCEEDED(EnumFunc(nullptr, 0, &Count, nullptr)) || Count == 0)
	{
		return 0;
	}

	TArray<XrExtensionProperties> Props;
	Props.SetNum((int32)Count);
	for (XrExtensionProperties& P : Props)
	{
		P = {XR_TYPE_EXTENSION_PROPERTIES};
	}
	if (!XR_SUCCEEDED(EnumFunc(nullptr, Count, &Count, Props.GetData())))
	{
		return 0;
	}

	for (uint32_t i = 0; i < Count; ++i)
	{
		if (FCStringAnsi::Strcmp(Props[(int32)i].extensionName, Name) == 0)
		{
			// An advertised extension is at least version 1; never report a
			// present extension as absent.
			return FMath::Max<uint32>(Props[(int32)i].extensionVersion, 1u);
		}
	}
	return 0;
}

bool FDisplayXRSession::CreateInstance()
{
	FCreatedInstance Created;
	if (!CreateInstanceAndSystem(xrGetInstanceProcAddrFunc, Created))
	{
		return false;
	}
	AdoptInstance(Created);
	return true;
}

void FDisplayXRSession::AdoptInstance(const FCreatedInstance& Created)
{
	Instance = Created.Instance;
	SystemId = Created.SystemId;
	ViewRigExtensionVersion = Created.ViewRigExtensionVersion;
	bHasViewRig = Created.bHasViewRig;
	bHasDisplayZones = Created.bHasDisplayZones;
	bHasHandTracking = Created.bHasHandTracking;
	bHasStylusInteraction = Created.bHasStylusInteraction;

	// Actions and suggested bindings are per instance and must exist before the
	// first xrAttachSessionActionSets.
	Controllers->OnInstanceCreated(Instance, xrGetInstanceProcAddrFunc, bHasStylusInteraction);
}

bool FDisplayXRSession::CreateInstanceAndSystem(PFN_xrGetInstanceProcAddr GetProcAddr, FCreatedInstance& Out)
{
	PFN_xrCreateInstance xrCreateInstanceFunc = nullptr;
	GetProcAddr(XR_NULL_HANDLE, "xrCreateInstance",
		(PFN_xrVoidFunction*)&xrCreateInstanceFunc);
	if (!xrCreateInstanceFunc)
	{
		UE_LOG(LogDisplayXRSession, Error, TEXT("DisplayXR Session: No xrCreateInstance"));
		return false;
	}

	// Core set: without these the plugin cannot function, so a rejection here is
	// a genuine hard failure. Everything appended after this point is optional
	// and is dropped by the retry below rather than taking the session with it.
	TArray<const char*> Extensions = {
		XR_DXR_DISPLAY_INFO_EXTENSION_NAME,
		XR_DXR_ATLAS_CAPTURE_EXTENSION_NAME,
#if PLATFORM_WINDOWS
		"XR_KHR_D3D12_enable",
		XR_DXR_WIN32_WINDOW_BINDING_EXTENSION_NAME,
#elif PLATFORM_MAC
		XR_DXR_COCOA_WINDOW_BINDING_EXTENSION_NAME,
#endif
	};
	const int32 CoreExtensionCount = Extensions.Num();

	// XR_DXR_view_rig (#396 W7): the runtime owns the view math. Probe BEFORE
	// requesting — xrCreateInstance FAILS outright on an unsupported extension,
	// so an older runtime must not see it in the list. Gate on the NAME, never on
	// SPEC_VERSION: the released runtime v2.0.0 advertises version 1 (numbering
	// restarted at the XR_EXT_*->XR_DXR_* rename) while carrying the full
	// spec-3 struct set, so a `>= 2` gate would reject a perfectly capable runtime.
	Out.ViewRigExtensionVersion = GetInstanceExtensionVersion(GetProcAddr, XR_DXR_VIEW_RIG_EXTENSION_NAME);
	Out.bHasViewRig = Out.ViewRigExtensionVersion != 0;
	if (Out.bHasViewRig)
	{
		Extensions.Add(XR_DXR_VIEW_RIG_EXTENSION_NAME);
	}
	UE_LOG(LogDisplayXRSession, Log, TEXT("DisplayXR Session: %s: %s (spec %u)"),
		TEXT(XR_DXR_VIEW_RIG_EXTENSION_NAME),
		Out.bHasViewRig ? TEXT("AVAILABLE (runtime owns the view math)")
		            : TEXT("ABSENT — stereo disabled, raw views passed through"),
		Out.ViewRigExtensionVersion);
	// The one place the spec version IS the gate: rig-frame hand joints
	// (spec 4, runtime #2189). An older runtime ignores the descriptor on the
	// joint locate and answers in base space without an error.
	UE_LOG(LogDisplayXRSession, Log, TEXT("DisplayXR Session: rig-scoped hand joints: %s"),
		Out.bHasViewRig && dxr_pose::RuntimeLocatesRigScopedHandJoints(Out.ViewRigExtensionVersion)
			? TEXT("YES (the rig is chained on xrLocateHandJointsEXT)")
			: TEXT("NO (runtime older than XR_DXR_view_rig spec 4 — hands are right only on a canvas centred on the display)"));

	// XR_DXR_display_zones (ADR-031, ADR-027): the sole region paradigm, and the
	// canvas source for the weave-to-texture editor preview (#38). Probed and
	// enabled here so the capability is known before anything wants to chain a
	// zone; nothing submits zones yet. Same rules as view_rig above — probe
	// first (xrCreateInstance fails outright on an unsupported extension) and
	// gate on the NAME, never on SPEC_VERSION.
	//
	// It must be enabled TOGETHER WITH ITS DEPENDENCIES. Per its header,
	// display_zones requires XR_DXR_local_3d_zone (whose XrLocal3DZoneMaskDXR it
	// reuses) and XR_DXR_view_rig (which frames each zone). OpenXR fails
	// xrCreateInstance with XR_ERROR_VALIDATION_FAILURE when an enabled
	// extension's dependencies are missing from the same list — enabling
	// display_zones alone took the whole session down, not just zones.
	const bool bZonesAdvertised = IsInstanceExtensionSupported(GetProcAddr, XR_DXR_DISPLAY_ZONES_EXTENSION_NAME);
	const bool bLocal3DZoneAdvertised = IsInstanceExtensionSupported(GetProcAddr, XR_DXR_LOCAL_3D_ZONE_EXTENSION_NAME);
	Out.bHasDisplayZones = bZonesAdvertised && bLocal3DZoneAdvertised && Out.bHasViewRig;
	if (Out.bHasDisplayZones)
	{
		Extensions.Add(XR_DXR_LOCAL_3D_ZONE_EXTENSION_NAME);
		Extensions.Add(XR_DXR_DISPLAY_ZONES_EXTENSION_NAME);
	}
	UE_LOG(LogDisplayXRSession, Log, TEXT("DisplayXR Session: %s: %s"),
		TEXT(XR_DXR_DISPLAY_ZONES_EXTENSION_NAME),
		Out.bHasDisplayZones
			? TEXT("AVAILABLE (zone-scoped locate + weave-to-texture canvas)")
			: (bZonesAdvertised
				? TEXT("ABSENT — advertised but a dependency is not; not enabled")
				: TEXT("ABSENT — single full-window canvas only")));
	if (bZonesAdvertised && !Out.bHasDisplayZones)
	{
		UE_LOG(LogDisplayXRSession, Warning,
			TEXT("DisplayXR Session: %s advertised but left disabled — %s missing, %s missing"),
			TEXT(XR_DXR_DISPLAY_ZONES_EXTENSION_NAME),
			bLocal3DZoneAdvertised ? TEXT("nothing") : TEXT(XR_DXR_LOCAL_3D_ZONE_EXTENSION_NAME),
			Out.bHasViewRig ? TEXT("nothing") : TEXT(XR_DXR_VIEW_RIG_EXTENSION_NAME));
	}

	// XR_EXT_hand_tracking: the standard Khronos extension the runtime serves
	// from its hand-tracking input providers (runtime ADR-034, #825 Tier 2 —
	// e.g. Ultraleap). Same rules as the DXR extensions above: probe first and
	// only then request. Whether the SYSTEM actually has a hand-tracking source
	// behind it is a separate question, answered per system by
	// XrSystemHandTrackingPropertiesEXT in QueryDisplayInfo — a runtime always
	// advertises the extension, but reports supportsHandTracking only when a
	// provider claimed the hand-tracking roles.
	Out.bHasHandTracking = IsInstanceExtensionSupported(GetProcAddr, XR_EXT_HAND_TRACKING_EXTENSION_NAME);
	if (Out.bHasHandTracking)
	{
		Extensions.Add(XR_EXT_HAND_TRACKING_EXTENSION_NAME);
	}
	UE_LOG(LogDisplayXRSession, Log, TEXT("DisplayXR Session: %s: %s"),
		TEXT(XR_EXT_HAND_TRACKING_EXTENSION_NAME),
		Out.bHasHandTracking ? TEXT("AVAILABLE (IHandTracker will be served)")
		                 : TEXT("ABSENT — no hand tracking"));

	// XR_LOGITECH_mx_ink_stylus_interaction: the Khronos interaction profile a
	// stylus input provider is served under. Same rules: probe, then request.
	// Without it the action set still binds khr/simple_controller, which every
	// controller profile can fall back to.
	Out.bHasStylusInteraction = IsInstanceExtensionSupported(GetProcAddr, DISPLAYXR_MX_INK_STYLUS_INTERACTION_EXTENSION_NAME);
	if (Out.bHasStylusInteraction)
	{
		Extensions.Add(DISPLAYXR_MX_INK_STYLUS_INTERACTION_EXTENSION_NAME);
	}
	UE_LOG(LogDisplayXRSession, Log, TEXT("DisplayXR Session: %s: %s"),
		TEXT(DISPLAYXR_MX_INK_STYLUS_INTERACTION_EXTENSION_NAME),
		Out.bHasStylusInteraction ? TEXT("AVAILABLE (stylus interaction profile will be bound)")
		                      : TEXT("ABSENT - controllers bound through khr/simple_controller only"));

	XrInstanceCreateInfo CreateInfo = {XR_TYPE_INSTANCE_CREATE_INFO};
	// The game's own name (#113). The runtime uses it to tell apps apart: it
	// groups two connections of one app by name (with the process tree or
	// exe as tie-break), titles a workspace tile with it when the window
	// has no title, and names an app-share source with it. A fixed name made
	// every Unreal game the same app. The fixed name is kept as a fallback.
	{
		const TCHAR* ProjectName = FApp::GetProjectName();
		const FTCHARToUTF8 Utf8Name(ProjectName != nullptr && ProjectName[0] != TEXT('\0') ? ProjectName : TEXT("DisplayXR Unreal Plugin"));
		int32 Len = FMath::Min(Utf8Name.Length(), XR_MAX_APPLICATION_NAME_SIZE - 1);
		// Cut on a UTF-8 character boundary: back off continuation bytes.
		while (Len > 0 && Len < Utf8Name.Length() && (static_cast<uint8>(Utf8Name.Get()[Len]) & 0xC0) == 0x80)
		{
			--Len;
		}
		FMemory::Memcpy(CreateInfo.applicationInfo.applicationName, Utf8Name.Get(), Len);
		CreateInfo.applicationInfo.applicationName[Len] = '\0';
	}
	UE_LOG(LogDisplayXRSession, Log, TEXT("DisplayXR Session: applicationName '%s'"),
		UTF8_TO_TCHAR(CreateInfo.applicationInfo.applicationName));
	CreateInfo.applicationInfo.applicationVersion = 1;
	FCStringAnsi::Strncpy(CreateInfo.applicationInfo.engineName, "Unreal Engine", XR_MAX_ENGINE_NAME_SIZE);
	CreateInfo.applicationInfo.engineVersion = 5;
	CreateInfo.applicationInfo.apiVersion = XR_MAKE_VERSION(1, 0, 0);
	CreateInfo.enabledExtensionCount = (uint32_t)Extensions.Num();
	CreateInfo.enabledExtensionNames = Extensions.GetData();

	XrResult Result = xrCreateInstanceFunc(&CreateInfo, &Out.Instance);

	// Retry with the core set if an optional extension was rejected. A runtime
	// may advertise an extension and still refuse to enable it — most often
	// because of an undeclared dependency, which surfaces as
	// XR_ERROR_VALIDATION_FAILURE against the list as a whole, naming no
	// culprit. Losing stereo or zones is bad; losing the entire session (no
	// instance, no HMD device, DisplayXR silently absent) is far worse, so
	// degrade instead of failing outright.
	if (!XR_SUCCEEDED(Result) && Extensions.Num() > CoreExtensionCount)
	{
		UE_LOG(LogDisplayXRSession, Error,
			TEXT("DisplayXR Session: xrCreateInstance failed (%d) with %d optional extension(s); ")
			TEXT("retrying with the core set only"),
			(int)Result, Extensions.Num() - CoreExtensionCount);

		Extensions.SetNum(CoreExtensionCount);
		Out.bHasViewRig = false;
		Out.ViewRigExtensionVersion = 0;
		Out.bHasDisplayZones = false;
		Out.bHasHandTracking = false;
		Out.bHasStylusInteraction = false;
		CreateInfo.enabledExtensionCount = (uint32_t)Extensions.Num();
		CreateInfo.enabledExtensionNames = Extensions.GetData();

		Result = xrCreateInstanceFunc(&CreateInfo, &Out.Instance);
		if (XR_SUCCEEDED(Result))
		{
			UE_LOG(LogDisplayXRSession, Warning,
				TEXT("DisplayXR Session: core-only instance created — the runtime advertised optional ")
				TEXT("extensions it would not enable. Stereo is DISABLED (no %s); rendering mono."),
				TEXT(XR_DXR_VIEW_RIG_EXTENSION_NAME));
		}
	}

	if (!XR_SUCCEEDED(Result))
	{
		UE_LOG(LogDisplayXRSession, Error, TEXT("DisplayXR Session: xrCreateInstance failed (%d)"), (int)Result);
		return false;
	}

	// Get system
	PFN_xrGetSystem xrGetSystemFunc = nullptr;
	GetProcAddr(Out.Instance, "xrGetSystem", (PFN_xrVoidFunction*)&xrGetSystemFunc);

	XrSystemGetInfo SystemGetInfo = {XR_TYPE_SYSTEM_GET_INFO};
	SystemGetInfo.formFactor = XR_FORM_FACTOR_HEAD_MOUNTED_DISPLAY;
	Result = xrGetSystemFunc ? xrGetSystemFunc(Out.Instance, &SystemGetInfo, &Out.SystemId) : XR_ERROR_FUNCTION_UNSUPPORTED;
	if (!XR_SUCCEEDED(Result))
	{
		UE_LOG(LogDisplayXRSession, Error, TEXT("DisplayXR Session: xrGetSystem failed (%d)"), (int)Result);
		// Destroy the instance now: at startup the caller unloads the runtime
		// next, and a handle left behind would be torn down at exit through a
		// null xrGetInstanceProcAddr (#98); a recreate must not leave one
		// alive either (the runtime keeps one live instance per process).
		PFN_xrDestroyInstance xrDestroyInstanceFunc = nullptr;
		GetProcAddr(Out.Instance, "xrDestroyInstance", (PFN_xrVoidFunction*)&xrDestroyInstanceFunc);
		if (xrDestroyInstanceFunc)
		{
			xrDestroyInstanceFunc(Out.Instance);
		}
		Out.Instance = XR_NULL_HANDLE;
		Out.SystemId = XR_NULL_SYSTEM_ID;
		return false;
	}

	UE_LOG(LogDisplayXRSession, Log, TEXT("DisplayXR Session: Instance created, SystemId=%llu"), (unsigned long long)Out.SystemId);
	return true;
}

void FDisplayXRSession::QueryDisplayInfo()
{
	PFN_xrGetSystemProperties xrGetSystemPropertiesFunc = nullptr;
	xrGetInstanceProcAddrFunc(Instance, "xrGetSystemProperties",
		(PFN_xrVoidFunction*)&xrGetSystemPropertiesFunc);
	if (!xrGetSystemPropertiesFunc)
	{
		return;
	}

	XrSystemProperties SystemProps = {XR_TYPE_SYSTEM_PROPERTIES};
	XrDisplayInfoDXR DisplayInfoExt = {};
	DisplayInfoExt.type = (XrStructureType)XR_TYPE_DISPLAY_INFO_DXR;

	// Where the panel sits on the desktop, so the game window can open there
	// (#93). Chain both the v16 origin and the v18 full info behind the display
	// info, as the Unity plug-in does: both belong to the enabled
	// XR_DXR_display_info, and a runtime skips a struct of its own extension
	// that is newer than it. Sentinels first: an older runtime leaves the fields
	// untouched, and (0,0) is a real answer (a panel that is the primary).
	XrDisplayDesktopPositionDXR DesktopPos = {};
	DesktopPos.type = (XrStructureType)XR_TYPE_DISPLAY_DESKTOP_POSITION_DXR;
	DesktopPos.left = INT32_MIN;
	DesktopPos.top = INT32_MIN;
	XrDisplayDesktopInfoDXR DesktopInfo = {};
	DesktopInfo.type = (XrStructureType)XR_TYPE_DISPLAY_DESKTOP_INFO_DXR;
	DesktopInfo.desktopRect.offset.x = INT32_MIN;
	DesktopInfo.desktopRect.offset.y = INT32_MIN;
	DesktopPos.next = &DesktopInfo;
	DisplayInfoExt.next = &DesktopPos;
	// XR_EXT_hand_tracking system support rides the same query, chained in
	// front of the display info (only when the extension was enabled — an
	// unknown struct type in the chain is a validation failure).
	XrSystemHandTrackingPropertiesEXT HandProps = {XR_TYPE_SYSTEM_HAND_TRACKING_PROPERTIES_EXT};
	if (bHasHandTracking)
	{
		HandProps.next = &DisplayInfoExt;
		SystemProps.next = &HandProps;
	}
	else
	{
		SystemProps.next = &DisplayInfoExt;
	}

	XrResult Result = xrGetSystemPropertiesFunc(Instance, SystemId, &SystemProps);
	bSystemSupportsHandTracking = bHasHandTracking && XR_SUCCEEDED(Result)
		&& HandProps.supportsHandTracking == XR_TRUE;
	if (bHasHandTracking)
	{
		UE_LOG(LogDisplayXRSession, Log,
			TEXT("DisplayXR Session: XrSystemHandTrackingPropertiesEXT.supportsHandTracking = %d%s"),
			(int)HandProps.supportsHandTracking,
			bSystemSupportsHandTracking ? TEXT("") : TEXT(" (no hand-tracking input provider registered or present — joints will not be served)"));
	}
	if (XR_SUCCEEDED(Result))
	{
		DisplayInfo.DisplayWidthMeters = DisplayInfoExt.displaySizeMeters.width;
		DisplayInfo.DisplayHeightMeters = DisplayInfoExt.displaySizeMeters.height;
		DisplayInfo.DisplayPixelWidth = (int32)DisplayInfoExt.displayPixelWidth;
		DisplayInfo.DisplayPixelHeight = (int32)DisplayInfoExt.displayPixelHeight;
		DisplayInfo.NominalViewerPosition = FVector(
			DisplayInfoExt.nominalViewerPositionInDisplaySpace.x,
			DisplayInfoExt.nominalViewerPositionInDisplaySpace.y,
			DisplayInfoExt.nominalViewerPositionInDisplaySpace.z);
		DisplayInfo.RecommendedViewScaleX = DisplayInfoExt.recommendedViewScaleX;
		DisplayInfo.RecommendedViewScaleY = DisplayInfoExt.recommendedViewScaleY;
		DisplayInfo.bIsValid = true;

		UE_LOG(LogDisplayXRSession, Log, TEXT("DisplayXR Session: Display %.3f x %.3f m, %d x %d px"),
			DisplayInfo.DisplayWidthMeters, DisplayInfo.DisplayHeightMeters,
			DisplayInfo.DisplayPixelWidth, DisplayInfo.DisplayPixelHeight);

		FDisplayXRDesktopPlacement& P = DesktopPlacement;
		P = FDisplayXRDesktopPlacement();
		if (DesktopInfo.desktopRect.offset.x != INT32_MIN && DesktopInfo.desktopRect.offset.y != INT32_MIN
			&& DesktopInfo.desktopRect.extent.width > 0 && DesktopInfo.desktopRect.extent.height > 0)
		{
			P.bHasOrigin = true;
			P.bHasFullInfo = true;
			P.Origin = FIntPoint(DesktopInfo.desktopRect.offset.x, DesktopInfo.desktopRect.offset.y);
			P.Size = FIntPoint(DesktopInfo.desktopRect.extent.width, DesktopInfo.desktopRect.extent.height);
			P.bIsPrimary = DesktopInfo.isPrimary == XR_TRUE;
			P.bPanelConfirmed = DesktopInfo.isPanelConfirmed == XR_TRUE;
			DesktopInfo.deviceName[XR_MAX_DISPLAY_DEVICE_NAME_SIZE_DXR - 1] = 0;
			P.DeviceName = UTF8_TO_TCHAR(DesktopInfo.deviceName);
			UE_LOG(LogDisplayXRSession, Log, TEXT("DisplayXR Session: panel monitor '%s' at %d,%d, %dx%d px (primary %d, 3D panel confirmed %d)"),
				*P.DeviceName, P.Origin.X, P.Origin.Y, P.Size.X, P.Size.Y, (int)P.bIsPrimary, (int)P.bPanelConfirmed);
		}
		else if (DesktopPos.left == 0 && DesktopPos.top == 0)
		{
			// v16: (0, 0) means the primary monitor or an unknown position.
			// Either way there is nowhere better to move the window.
			UE_LOG(LogDisplayXRSession, Log, TEXT("DisplayXR Session: panel origin 0,0 (the primary monitor, or unknown)"));
		}
		else if (DesktopPos.left != INT32_MIN && DesktopPos.top != INT32_MIN)
		{
			P.bHasOrigin = true;
			P.Origin = FIntPoint(DesktopPos.left, DesktopPos.top);
			UE_LOG(LogDisplayXRSession, Log, TEXT("DisplayXR Session: panel origin at %d,%d (runtime without the full desktop info)"),
				P.Origin.X, P.Origin.Y);
		}
		else
		{
			UE_LOG(LogDisplayXRSession, Log, TEXT("DisplayXR Session: the runtime gave no panel position"));
		}
	}
}

namespace
{
	// The mode the runtime reports active for this session (isActive, v13+).
	const XrDisplayRenderingModeInfoDXR* FindActiveMode(const TArray<XrDisplayRenderingModeInfoDXR>& Modes)
	{
		for (const XrDisplayRenderingModeInfoDXR& M : Modes)
		{
			if (M.isActive) return &M;
		}
		return nullptr;
	}

	const XrDisplayRenderingModeInfoDXR* FindModeByIndex(const TArray<XrDisplayRenderingModeInfoDXR>& Modes, int32 ModeIndex)
	{
		if (ModeIndex < 0) return nullptr;
		for (const XrDisplayRenderingModeInfoDXR& M : Modes)
		{
			if ((int32)M.modeIndex == ModeIndex) return &M;
		}
		return nullptr;
	}

	// The 3D entry (hardware 3D, 2+ views) or the 2D entry (hardware 2D).
	// For 3D it is the LAST match, which is what the plug-in picked before
	// ADR-065 on runtimes that listed several 3D modes; since ADR-065 there is
	// exactly one of each.
	const XrDisplayRenderingModeInfoDXR* FindModeForKind(const TArray<XrDisplayRenderingModeInfoDXR>& Modes, bool bMode3D)
	{
		const XrDisplayRenderingModeInfoDXR* Found = nullptr;
		for (const XrDisplayRenderingModeInfoDXR& M : Modes)
		{
			if (bMode3D && M.hardwareDisplay3D && M.viewCount >= 2)
			{
				Found = &M;
			}
			else if (!bMode3D && !M.hardwareDisplay3D)
			{
				return &M;
			}
		}
		return Found;
	}
}

bool FDisplayXRSession::EnumerateRenderingModes(TArray<XrDisplayRenderingModeInfoDXR>& OutModes) const
{
	OutModes.Reset();
	if (!xrEnumerateDisplayRenderingModesFunc || Session == XR_NULL_HANDLE)
	{
		return false;
	}

	uint32_t ModeCount = 0;
	XrResult Result = xrEnumerateDisplayRenderingModesFunc(Session, 0, &ModeCount, nullptr);
	if (!XR_SUCCEEDED(Result) || ModeCount == 0)
	{
		UE_LOG(LogDisplayXRSession, Warning, TEXT("DisplayXR Session: No rendering modes found (%d)"), (int)Result);
		return false;
	}

	// Zeroed, so a runtime that predates a field (isActive is v13) leaves it 0.
	OutModes.SetNumZeroed(ModeCount);
	for (XrDisplayRenderingModeInfoDXR& M : OutModes)
	{
		M.type = (XrStructureType)XR_TYPE_DISPLAY_RENDERING_MODE_INFO_DXR;
		M.next = nullptr;
	}

	Result = xrEnumerateDisplayRenderingModesFunc(Session, ModeCount, &ModeCount, OutModes.GetData());
	if (!XR_SUCCEEDED(Result))
	{
		UE_LOG(LogDisplayXRSession, Warning, TEXT("DisplayXR Session: xrEnumerateDisplayRenderingModesDXR failed (%d)"), (int)Result);
		OutModes.Reset();
		return false;
	}
	OutModes.SetNum((int32)ModeCount);
	return true;
}

void FDisplayXRSession::ApplyRenderingMode_Locked(const XrDisplayRenderingModeInfoDXR& M, const TCHAR* Why)
{
	const int32 ReadIdx = ViewConfigReadIndex.Load();
	const FDisplayXRViewConfig& Current = ViewConfigBuffer[ReadIdx];
	const int32 WriteIdx = 1 - ReadIdx;
	FDisplayXRViewConfig& VC = ViewConfigBuffer[WriteIdx];

	VC = Current;
	VC.TileColumns = FMath::Max(1, (int32)M.tileColumns);
	VC.TileRows = FMath::Max(1, (int32)M.tileRows);
	VC.ScaleX = M.viewScaleX > 0.0f ? M.viewScaleX : 1.0f;
	VC.ScaleY = M.viewScaleY > 0.0f ? M.viewScaleY : 1.0f;
	// viewWidthPixels = viewScaleX x the physical display width, which is more
	// reliable than displayPixelWidth (some runtimes report DPI-scaled pixels).
	if (M.viewWidthPixels > 0 && M.viewHeightPixels > 0 && M.viewScaleX > 0.0f && M.viewScaleY > 0.0f)
	{
		VC.DisplayPixelW = (int32)(M.viewWidthPixels / M.viewScaleX);
		VC.DisplayPixelH = (int32)(M.viewHeightPixels / M.viewScaleY);
	}
	ViewConfigReadIndex.Store(WriteIdx);
	AppliedModeIndex = (int32)M.modeIndex;

	UE_LOG(LogDisplayXRSession, Log, TEXT("DisplayXR Session: %s — mode %u '%s' (%s): %dx%d tiles, scale %.2fx%.2f, display %dx%d px"),
		Why, M.modeIndex, ANSI_TO_TCHAR(M.modeName), M.hardwareDisplay3D ? TEXT("3D") : TEXT("2D"),
		VC.TileColumns, VC.TileRows, VC.ScaleX, VC.ScaleY, VC.DisplayPixelW, VC.DisplayPixelH);
}

void FDisplayXRSession::QueryRenderingModes()
{
	if (!xrEnumerateDisplayRenderingModesFunc || Session == XR_NULL_HANDLE)
	{
		UE_LOG(LogDisplayXRSession, Log, TEXT("DisplayXR Session: No rendering mode enumeration available"));
		return;
	}

	TArray<XrDisplayRenderingModeInfoDXR> Modes;
	if (!EnumerateRenderingModes(Modes))
	{
		return;
	}

	for (const XrDisplayRenderingModeInfoDXR& M : Modes)
	{
		UE_LOG(LogDisplayXRSession, Log, TEXT("DisplayXR Session: Mode[%d] '%s' views=%d scale=%.2fx%.2f tiles=%dx%d viewPx=%dx%d hw3D=%d active=%d"),
			M.modeIndex, ANSI_TO_TCHAR(M.modeName), M.viewCount,
			M.viewScaleX, M.viewScaleY, M.tileColumns, M.tileRows,
			M.viewWidthPixels, M.viewHeightPixels, (int)M.hardwareDisplay3D, (int)M.isActive);

		// Worst-case atlas across ALL modes (INV-4.2): tileCount × per-view px.
		// viewWidthPixels is already viewScaleX × displayPixelWidth.
		MaxAtlasW = FMath::Max<uint32>(MaxAtlasW, (uint32)M.tileColumns * (uint32)M.viewWidthPixels);
		MaxAtlasH = FMath::Max<uint32>(MaxAtlasH, (uint32)M.tileRows * (uint32)M.viewHeightPixels);
	}

	if (MaxAtlasW > 0 && MaxAtlasH > 0)
	{
		UE_LOG(LogDisplayXRSession, Log, TEXT("DisplayXR Session: Worst-case atlas across %d modes: %ux%u"),
			Modes.Num(), MaxAtlasW, MaxAtlasH);
	}

	FScopeLock Lock(&RenderingModeLock);
	RenderingModes = Modes;
	// The mode the runtime says is active. A runtime that predates isActive
	// (v13) reports none: keep the old assumption, the 3D mode.
	if (const XrDisplayRenderingModeInfoDXR* Active = FindActiveMode(RenderingModes))
	{
		ApplyRenderingMode_Locked(*Active, TEXT("Starting in the active mode"));
	}
	else if (const XrDisplayRenderingModeInfoDXR* Mode3D = FindModeForKind(RenderingModes, true))
	{
		ApplyRenderingMode_Locked(*Mode3D, TEXT("No mode reported active; using the 3D mode"));
	}
}

void FDisplayXRSession::RefreshRenderingModes(int32 PreferModeIndex, const TCHAR* Why)
{
	// The XR call stays outside the lock.
	TArray<XrDisplayRenderingModeInfoDXR> Modes;
	if (!EnumerateRenderingModes(Modes))
	{
		return;
	}

	FScopeLock Lock(&RenderingModeLock);
	RenderingModes = Modes;
	const XrDisplayRenderingModeInfoDXR* M = FindModeByIndex(RenderingModes, PreferModeIndex);
	if (!M)
	{
		M = FindActiveMode(RenderingModes);
	}
	if (!M)
	{
		UE_LOG(LogDisplayXRSession, Verbose, TEXT("DisplayXR Session: %s — no active mode in the table; view config kept"), Why);
		return;
	}
	// Re-apply even when the index is unchanged; publishing is cheap.
	ApplyRenderingMode_Locked(*M, Why);
}

void FDisplayXRSession::GetWorstCaseAtlasSize(uint32& OutW, uint32& OutH) const
{
	OutW = MaxAtlasW;
	OutH = MaxAtlasH;
	if (OutW == 0 || OutH == 0)
	{
		// Mode table not yet enumerable (pre-session on Windows) — full panel
		// pixels, the true worst case for every current mode set. See the
		// header comment on this function.
		OutW = DisplayInfo.DisplayPixelWidth  > 0 ? (uint32)DisplayInfo.DisplayPixelWidth  : 3840;
		OutH = DisplayInfo.DisplayPixelHeight > 0 ? (uint32)DisplayInfo.DisplayPixelHeight : 2160;
	}
}

bool FDisplayXRSession::CreateSession()
{
	PFN_xrCreateSession xrCreateSessionFunc = nullptr;
	xrGetInstanceProcAddrFunc(Instance, "xrCreateSession",
		(PFN_xrVoidFunction*)&xrCreateSessionFunc);
	if (!xrCreateSessionFunc)
	{
		return false;
	}

	XrSessionCreateInfo SessionCreateInfo = {XR_TYPE_SESSION_CREATE_INFO};
	SessionCreateInfo.systemId = SystemId;
	// No graphics binding chain — the runtime will use its own compositor.
	// The HWND is bound later via XR_DXR_win32_window_binding, or by
	// re-creating the session once the game window is available.

	XrResult Result = xrCreateSessionFunc(Instance, &SessionCreateInfo, &Session);
	if (!XR_SUCCEEDED(Result))
	{
		UE_LOG(LogDisplayXRSession, Warning, TEXT("DisplayXR Session: xrCreateSession failed (%d)"), (int)Result);
		return false;
	}

	// Create LOCAL reference space for xrLocateViews
	PFN_xrCreateReferenceSpace xrCreateReferenceSpaceFunc = nullptr;
	xrGetInstanceProcAddrFunc(Instance, "xrCreateReferenceSpace",
		(PFN_xrVoidFunction*)&xrCreateReferenceSpaceFunc);
	if (xrCreateReferenceSpaceFunc)
	{
		XrReferenceSpaceCreateInfo SpaceCreateInfo = {XR_TYPE_REFERENCE_SPACE_CREATE_INFO};
		SpaceCreateInfo.referenceSpaceType = XR_REFERENCE_SPACE_TYPE_LOCAL;
		SpaceCreateInfo.poseInReferenceSpace.orientation = {0, 0, 0, 1};
		SpaceCreateInfo.poseInReferenceSpace.position = {0, 0, 0};
		xrCreateReferenceSpaceFunc(Session, &SpaceCreateInfo, &ViewSpace);
	}

	// Resolve extension function pointers
	xrGetInstanceProcAddrFunc(Instance, "xrRequestDisplayModeDXR",
		(PFN_xrVoidFunction*)&xrRequestDisplayModeFunc);
	xrGetInstanceProcAddrFunc(Instance, "xrRequestDisplayRenderingModeDXR",
		(PFN_xrVoidFunction*)&xrRequestDisplayRenderingModeFunc);
	xrGetInstanceProcAddrFunc(Instance, "xrEnumerateDisplayRenderingModesDXR",
		(PFN_xrVoidFunction*)&xrEnumerateDisplayRenderingModesFunc);
	xrGetInstanceProcAddrFunc(Instance, "xrCaptureAtlasDXR",
		(PFN_xrVoidFunction*)&xrCaptureAtlasFunc);

	// Query rendering modes to get tile layout and view dimensions
	QueryRenderingModes();

	CreateHandTrackers();
	Controllers->OnSessionCreated(Session);

	UE_LOG(LogDisplayXRSession, Log, TEXT("DisplayXR Session: Session created"));
	return true;
}

// =============================================================================
// Per-frame tick
// =============================================================================

void FDisplayXRSession::Tick()
{
	if (!bActive || Instance == XR_NULL_HANDLE || Session == XR_NULL_HANDLE)
	{
		return;
	}

	// NOTE: the game thread does NOT poll xrPollEvent. The session is begun and
	// driven to FOCUSED synchronously in CreateSessionWithGraphics (warmup loop,
	// before the compositor thread starts), and ongoing lifecycle events are
	// pumped on the compositor thread via PumpEvents() — serialized with the
	// frame calls. Polling here (game thread) while the compositor thread is
	// mid-frame deadlocks the in-process native compositor.

	// Locate views for eye tracking data
	if (bSessionRunning.Load() && Session != XR_NULL_HANDLE && ViewSpace != XR_NULL_HANDLE)
	{
		static bool bFirstLocate = true;
		if (bFirstLocate)
		{
			UE_LOG(LogDisplayXRSession, Log, TEXT("DisplayXR Session: First LocateViews call..."));
			GLog->Flush();
		}
		LocateViews();
		LocateHandJoints();
		SyncControllers();
		if (bFirstLocate)
		{
			UE_LOG(LogDisplayXRSession, Log, TEXT("DisplayXR Session: First LocateViews returned"));
			GLog->Flush();
			bFirstLocate = false;
		}
	}
}

void FDisplayXRSession::LocateViews()
{
	// Parked between editor play sessions: the session is still bound to a
	// window that no longer exists, and locating against it returns garbage.
	// Keep the last-good view data — stale but stable — until the rebind.
	if (bParkedForRebind.Load())
	{
		return;
	}

	// Resolve once and cache (instance-level function, valid for the instance's
	// lifetime) instead of a by-name lookup every frame (#78).
	if (!xrLocateViewsFunc)
	{
		xrGetInstanceProcAddrFunc(Instance, "xrLocateViews",
			(PFN_xrVoidFunction*)&xrLocateViewsFunc);
		if (!xrLocateViewsFunc)
		{
			return;
		}
	}

	XrViewLocateInfo LocateInfo = {XR_TYPE_VIEW_LOCATE_INFO};
	// Must match the type passed to xrBeginSession below. PRIMARY_STEREO reports
	// exactly 2 views and bounds what we may submit — see
	// DisplayXRMaxSubmittedViews (DisplayXRSession.h) for why we stay on it and
	// what moving to PRIMARY_MULTIVIEW_DXR would take.
	LocateInfo.viewConfigurationType = XR_VIEW_CONFIGURATION_TYPE_PRIMARY_STEREO;
	LocateInfo.displayTime = (XrTime)PredictedDisplayTime.Load();
	LocateInfo.space = ViewSpace;

	// -----------------------------------------------------------------------
	// XR_DXR_view_rig (#396 W7, ADR-024): chain the rig descriptor so the
	// runtime returns render-ready XrView{pose, fov} instead of raw eyes we
	// would have to run Kooima on ourselves. The rig is strictly per-locate —
	// animating convergence or virtual display height is just different values
	// next frame — and the descriptor carries NO clip parameters (near/far and
	// the reverse-Z convention stay app-side) and NO placement parameters (the
	// runtime owns the window/canvas geometry it already knows from the window
	// binding). A locate that chains nothing keeps the raw-eye behavior.
	// -----------------------------------------------------------------------
	const FDisplayXRTunables T = GetTunables();

	// Scene transform: the display plane (display rig) or the camera (camera
	// rig) pose in the locate space. Identity when the app hasn't set one.
	// Read purely for diagnostics now — the rig pose is identity (see below).
	FVector ScenePos;
	FQuat SceneOrient;
	bool bSceneEnabled = false;
	GetSceneTransform(ScenePos, SceneOrient, bSceneEnabled);

	// IDENTITY, deliberately — do NOT forward the scene/camera transform here.
	// XrView.pose comes back in the LOCATE space, i.e. rig pose + eye
	// displacement, and the rig orientation is baked into the returned fov.
	// UE already applies camera placement and rotation itself
	// (CalculateStereoViewOffset rotates our Offset by ViewRotation and adds it
	// to ViewLocation), so forwarding the camera transform double-counts both.
	// Measured with the camera at (0,0,50): submitting that pose returned
	// view[0].pos=(0,2.932,68.593) — 50 of which was the camera — and a camera
	// rotation of pitch 19.9 deg came back as a fov with angleLeft/angleRight
	// BOTH positive (frustum skewed by the rotation). With identity the runtime
	// returns the camera-local eye displacement and an unrotated off-axis fov,
	// which is exactly what UE consumes.
	XrPosef RigPose;
	RigPose.orientation = {0.0f, 0.0f, 0.0f, 1.0f};
	RigPose.position = {0.0f, 0.0f, 0.0f};

	XrDisplayRigDXR DisplayRig = {XR_TYPE_DISPLAY_RIG_DXR};
	XrCameraRigDXR CameraRig = {XR_TYPE_CAMERA_RIG_DXR};

	if (bHasViewRig)
	{
		if (T.bCameraCentric)
		{
			// Camera rig factors are ABSOLUTE scales (a stereo camera's
			// inter-axial is not bounded to a natural IPD), unlike the display
			// rig's relative [0,1] factors.
			CameraRig.pose = RigPose;
			CameraRig.ipdFactor = T.IpdFactor;
			CameraRig.parallaxFactor = T.ParallaxFactor;
			CameraRig.convergenceDiopters = T.InvConvergenceDistance;
			CameraRig.verticalFov = T.FovOverride > 0.0f ? T.FovOverride : 0.6283185307f; // ~36 deg
			// The runtime returns the eye in metres x metersToVirtual, which
			// OpenXRPositionToUE then converts to UE centimetres. 1.0 by default;
			// with bScaleDepthWithConvergence, 1 / (convergence x nominal distance)
			// so the rig's gain stays 1 at any convergence (XR_DXR_view_rig 3, #90).
			CameraRig.metersToVirtual = dxr_pose::CameraRigMetersToVirtual(T.bScaleDepthWithConvergence,
				T.InvConvergenceDistance, DisplayInfo.bIsValid ? (float)DisplayInfo.NominalViewerPosition.Z : 0.0f);
			LocateInfo.next = &CameraRig;
		}
		else
		{
			// virtual_display_height is FIXED (it does not scale with the
			// window): m2v = vdh / canvas height, so world-scale objects get
			// physically smaller as the canvas shrinks. The runtime resolves the
			// canvas, so we no longer compute the window rect ourselves.
			DisplayRig.pose = RigPose;
			// METRES, despite UDisplayXRDisplay's "world units" doc comment: the
			// old path fed this straight to Kooima as metres and derived the UE
			// screen height as vdh*100. Measured: a rig with vdh=2.0 yields a
			// 200-UE-unit virtual display, so 2.0 means 2 metres.
			DisplayRig.virtualDisplayHeight = T.VirtualDisplayHeight > 0.0f
				? T.VirtualDisplayHeight
				: (DisplayInfo.DisplayHeightMeters > 0.0f ? DisplayInfo.DisplayHeightMeters : 0.194f);
			DisplayRig.ipdFactor = T.IpdFactor;
			DisplayRig.parallaxFactor = T.ParallaxFactor;
			DisplayRig.perspectiveFactor = T.PerspectiveFactor;
			LocateInfo.next = &DisplayRig;
		}
	}

	// -----------------------------------------------------------------------
	// XR_DXR_display_zones (#38): zone-scoped locate for the editor weave-to-
	// texture preview. The zone rect IS the canvas — the runtime frames the
	// Kooima projection to it instead of the full window. One full-window zone
	// (rect = proxy client size at origin, zoneId 1); the compositor chains the
	// same-valued zone on the projection layer at xrEndFrame. Prepended so the
	// rig descriptor above stays chained. Inactive (nothing chained) outside
	// the editor texture-mode preview — the game path is untouched.
	// -----------------------------------------------------------------------
	XrDisplayZoneDXR Zone = {(XrStructureType)XR_TYPE_DISPLAY_ZONE_DXR};
	uint32 ZoneW = 0, ZoneH = 0;
	// Gated on the LIVE binding, not the editor's request flag: if the shared
	// texture failed and the compositor fell back to handle mode, chaining a
	// zone here while xrEndFrame submits none would mis-frame every frame.
	if (bHasDisplayZones && bTextureModeBound
		&& FDisplayXRPlatform::GetEditorZoneSize(ZoneW, ZoneH))
	{
		Zone.zoneId = 1;
		Zone.rect.offset = {0, 0};
		Zone.rect.extent = {(int32_t)ZoneW, (int32_t)ZoneH};
		Zone.next = LocateInfo.next;
		LocateInfo.next = &Zone;

		static bool bLoggedZoneLocate = false;
		if (!bLoggedZoneLocate)
		{
			bLoggedZoneLocate = true;
			UE_LOG(LogDisplayXRSession, Log,
				TEXT("DisplayXR Session: zone-scoped locate active — zone 1 = %ux%u (canvas)"),
				ZoneW, ZoneH);
		}
	}

	XrViewState ViewState = {XR_TYPE_VIEW_STATE};
	// Raw rig channel (XR_DXR_view_rig): the runtime fills in where the
	// PHYSICAL display plane sits in the locate space and the canvas size the
	// rig math ran on. The hand-joint path needs both — joints are located in
	// LOCAL and rebased onto that plane (runtime #1370). Output-only; chained
	// on the view STATE, not the locate info.
	XrViewDisplayRawDXR RigRawOut = {(XrStructureType)XR_TYPE_VIEW_DISPLAY_RAW_DXR};
	if (bHasViewRig)
	{
		ViewState.next = &RigRawOut;
	}
	XrView Views[8];
	for (int i = 0; i < 8; i++) Views[i] = {XR_TYPE_VIEW};
	uint32_t ViewCount = 0;

	XrResult Result = xrLocateViewsFunc(Session, &LocateInfo, &ViewState, 8, &ViewCount, Views);

	// Diagnostic: log even on failure
	static int32 LocateFailCount = 0;
	if (!XR_SUCCEEDED(Result) || ViewCount == 0)
	{
		LocateFailCount++;
		if (LocateFailCount <= 3 || LocateFailCount % 300 == 0)
		{
			UE_LOG(LogDisplayXRSession, Warning,
				TEXT("LocateViews FAILED #%d: result=%d viewCount=%u session=%llu space=%llu displayTime=%lld"),
				LocateFailCount, (int)Result, ViewCount,
				(unsigned long long)Session, (unsigned long long)LocateInfo.space,
				(long long)LocateInfo.displayTime);
			GLog->Flush();
		}
		return;
	}

	// Diagnostic: log raw xrLocateViews output periodically
	static int32 LocateCount = 0;
	LocateCount++;
	if (LocateCount <= 3 || LocateCount % 300 == 0)
	{
		uint64 Flags = ViewState.viewStateFlags;
		bool bPosTrk = (Flags & XR_VIEW_STATE_POSITION_TRACKED_BIT) != 0;
		bool bPosVal = (Flags & XR_VIEW_STATE_POSITION_VALID_BIT) != 0;
		UE_LOG(LogDisplayXRSession, Log,
			TEXT("LocateViews #%d: result=%d views=%u flags=0x%llx posValid=%d posTracked=%d displayTime=%lld"),
			LocateCount, (int)Result, ViewCount, (unsigned long long)Flags, bPosVal, bPosTrk, (long long)LocateInfo.displayTime);
		if (ViewCount >= 2)
		{
			UE_LOG(LogDisplayXRSession, Log,
				TEXT("  Eye[0]=(%f, %f, %f) Eye[1]=(%f, %f, %f)"),
				Views[0].pose.position.x, Views[0].pose.position.y, Views[0].pose.position.z,
				Views[1].pose.position.x, Views[1].pose.position.y, Views[1].pose.position.z);
		}

		// --- view-rig diagnostics: exactly what we submitted vs what came back ---
		if (bHasViewRig)
		{
			if (T.bCameraCentric)
			{
				UE_LOG(LogDisplayXRSession, Log,
					TEXT("  RIG=camera sceneEnabled=%d pose.pos=(%.3f,%.3f,%.3f) pose.quat=(%.3f,%.3f,%.3f,%.3f) "
					     "ipd=%.3f par=%.3f convDpt=%.4f vfov=%.4f m2v=%.3f"),
					bSceneEnabled ? 1 : 0,
					CameraRig.pose.position.x, CameraRig.pose.position.y, CameraRig.pose.position.z,
					CameraRig.pose.orientation.x, CameraRig.pose.orientation.y,
					CameraRig.pose.orientation.z, CameraRig.pose.orientation.w,
					CameraRig.ipdFactor, CameraRig.parallaxFactor,
					CameraRig.convergenceDiopters, CameraRig.verticalFov, CameraRig.metersToVirtual);
			}
			else
			{
				UE_LOG(LogDisplayXRSession, Log,
					TEXT("  RIG=display sceneEnabled=%d(scene=%.1f,%.1f,%.1f) pose.pos=(%.3f,%.3f,%.3f) pose.quat=(%.3f,%.3f,%.3f,%.3f) "
					     "vdh=%.3f ipd=%.3f par=%.3f persp=%.3f"),
					bSceneEnabled ? 1 : 0, ScenePos.X, ScenePos.Y, ScenePos.Z,
					DisplayRig.pose.position.x, DisplayRig.pose.position.y, DisplayRig.pose.position.z,
					DisplayRig.pose.orientation.x, DisplayRig.pose.orientation.y,
					DisplayRig.pose.orientation.z, DisplayRig.pose.orientation.w,
					DisplayRig.virtualDisplayHeight, DisplayRig.ipdFactor,
					DisplayRig.parallaxFactor, DisplayRig.perspectiveFactor);
			}
			UE_LOG(LogDisplayXRSession, Log,
				TEXT("  RETURNED view[0].pos=(%.3f,%.3f,%.3f) fov(L,R,U,D)=(%.4f,%.4f,%.4f,%.4f)"),
				Views[0].pose.position.x, Views[0].pose.position.y, Views[0].pose.position.z,
				Views[0].fov.angleLeft, Views[0].fov.angleRight,
				Views[0].fov.angleUp, Views[0].fov.angleDown);
		}
		GLog->Flush();
	}

	// Keep the rig this successful locate chained, for the hand-joint locate
	// that follows on this thread (LocateHandJoints, XR_DXR_view_rig spec 4):
	// the joints must come back in exactly the frame these views are in. The
	// zone is not part of it — the runtime takes the canvas (zone included)
	// from this view locate.
	LastLocatedRig = ELocatedRig::None;
	if (bHasViewRig)
	{
		if (T.bCameraCentric)
		{
			LastCameraRig = CameraRig;
			LastCameraRig.next = nullptr;
			LastLocatedRig = ELocatedRig::Camera;
		}
		else
		{
			LastDisplayRig = DisplayRig;
			LastDisplayRig.next = nullptr;
			LastLocatedRig = ELocatedRig::Display;
		}
	}

	// Store the raw rig channel. eyeCountOutput > 0 is the "runtime filled it"
	// signal (the cube reference uses the same test); a zeroed struct means
	// the runtime did not recognise the chain.
	{
		const int32 WriteIdx = 1 - RigRawReadIndex.Load();
		FDisplayXRRigRaw& RR = RigRawBuffer[WriteIdx];
		RR.bValid = bHasViewRig && RigRawOut.eyeCountOutput > 0;
		if (RR.bValid)
		{
			RR.DisplayPlanePose = RigRawOut.displayPlanePose;
			RR.CanvasWidthMeters = RigRawOut.canvasSizeMeters.width;
			RR.CanvasHeightMeters = RigRawOut.canvasSizeMeters.height;
			RR.bIsTracking = RigRawOut.isTracking == XR_TRUE;
		}
		else
		{
			RR = FDisplayXRRigRaw();
		}
		RigRawReadIndex.Store(WriteIdx);
	}

	// Store the located view poses (LOCAL locate space; with the rig chained,
	// render-ready and rig-relative — see GetEyePositions in the header)
	const bool bTracked = (ViewState.viewStateFlags & XR_VIEW_STATE_POSITION_TRACKED_BIT) != 0;
	{
		const int32 WriteIdx = 1 - EyeDataReadIndex.Load();
		FEyeData& ED = EyeDataBuffer[WriteIdx];
		auto Quat = [](const XrQuaternionf& q) { return FQuat(q.x, q.y, q.z, q.w); };
		if (ViewCount >= 2)
		{
			ED.LeftEye = FVector(Views[0].pose.position.x, Views[0].pose.position.y, Views[0].pose.position.z);
			ED.RightEye = FVector(Views[1].pose.position.x, Views[1].pose.position.y, Views[1].pose.position.z);
			ED.LeftOrient = Quat(Views[0].pose.orientation);
			ED.RightOrient = Quat(Views[1].pose.orientation);
			ED.LeftFov = Views[0].fov;
			ED.RightFov = Views[1].fov;
		}
		else if (ViewCount >= 1)
		{
			ED.LeftEye = FVector(Views[0].pose.position.x, Views[0].pose.position.y, Views[0].pose.position.z);
			ED.RightEye = ED.LeftEye;
			ED.LeftOrient = ED.RightOrient = Quat(Views[0].pose.orientation);
			ED.LeftFov = ED.RightFov = Views[0].fov;
		}
		ED.bTracked = bTracked;
		EyeDataReadIndex.Store(WriteIdx);
	}
}

void FDisplayXRSession::ApplyPreTableLayout(bool bMode3D)
{
	// Caller holds RenderingModeLock. Only reached when the runtime has no mode
	// table (no xrEnumerateDisplayRenderingModesDXR), so the pre-ADR-065 defaults.
	const int32 ReadIdx = ViewConfigReadIndex.Load();
	const FDisplayXRViewConfig& Current = ViewConfigBuffer[ReadIdx];

	const int32 WriteIdx = 1 - ReadIdx;
	FDisplayXRViewConfig& VC = ViewConfigBuffer[WriteIdx];

	// Preserve display pixel dimensions
	VC.DisplayPixelW = Current.DisplayPixelW;
	VC.DisplayPixelH = Current.DisplayPixelH;

	if (bMode3D)
	{
		// 3D mode: 2 columns, 1 row, each view at scale 0.5x0.5
		// Atlas covers the top half of the swapchain (two half-res views side by side)
		VC.TileColumns = 2;
		VC.TileRows = 1;
		VC.ScaleX = 0.5f;
		VC.ScaleY = 0.5f;
	}
	else
	{
		// 2D mode: 1x1 tiles @ scale 1x1
		VC.TileColumns = 1;
		VC.TileRows = 1;
		VC.ScaleX = 1.0f;
		VC.ScaleY = 1.0f;
	}

	ViewConfigReadIndex.Store(WriteIdx);
}

// =============================================================================
// Public API
// =============================================================================

FDisplayXRViewConfig FDisplayXRSession::GetViewConfig() const
{
	const int32 ReadIdx = ViewConfigReadIndex.Load();
	return ViewConfigBuffer[ReadIdx];
}

void FDisplayXRSession::GetEyePositions(FVector& OutLeft, FVector& OutRight, bool& bOutTracked) const
{
	const int32 ReadIdx = EyeDataReadIndex.Load();
	const FEyeData& ED = EyeDataBuffer[ReadIdx];
	OutLeft = ED.LeftEye;
	OutRight = ED.RightEye;
	bOutTracked = ED.bTracked;
}

bool FDisplayXRSession::GetViewData(int32 ViewIndex, FVector& OutPos, FQuat& OutOrient, XrFovf& OutFov) const
{
	if (ViewIndex < 0 || ViewIndex > 1) return false;
	const int32 ReadIdx = EyeDataReadIndex.Load();
	const FEyeData& ED = EyeDataBuffer[ReadIdx];
	OutPos    = (ViewIndex == 0) ? ED.LeftEye    : ED.RightEye;
	OutOrient = (ViewIndex == 0) ? ED.LeftOrient : ED.RightOrient;
	OutFov    = (ViewIndex == 0) ? ED.LeftFov    : ED.RightFov;
	return true;
}

bool FDisplayXRSession::RequestDisplayMode(bool bMode3D)
{
	if (Session == XR_NULL_HANDLE)
	{
		return false;
	}
	const TCHAR* Kind = bMode3D ? TEXT("3D") : TEXT("2D");

	// Both calls only forward the request: the runtime returns XR_SUCCESS at
	// call time and answers later with XrEventDataRenderingModeChangedDXR (the
	// layout follows it in PumpEvents) or XrEventDataDisplayModeRequestDeniedDXR
	// (XR_DXR_display_info v17). So the view config is never touched here.
	int32 ModeIndex = -1;
	bool bHaveTable = false;
	bool bAlreadyActive = false;
	{
		FScopeLock Lock(&RenderingModeLock);
		bHaveTable = RenderingModes.Num() > 0;
		if (const XrDisplayRenderingModeInfoDXR* M = FindModeForKind(RenderingModes, bMode3D))
		{
			ModeIndex = (int32)M->modeIndex;
			// Only when nothing is in flight: after a 3D request that has not
			// been answered yet, a 2D request must still go out, or the 3D
			// switch would land after it and win.
			bAlreadyActive = ModeIndex == AppliedModeIndex && PendingModeRequest.Load() < 0;
		}
	}

	if (!bHaveTable)
	{
		// Runtime without a mode table: xrRequestDisplayModeDXR is still the
		// mode switch there, and no mode event follows (the old behaviour).
		if (!xrRequestDisplayModeFunc)
		{
			return false;
		}
		const XrResult Result = xrRequestDisplayModeFunc(Session, bMode3D ? XR_DISPLAY_MODE_3D_DXR : XR_DISPLAY_MODE_2D_DXR);
		if (!XR_SUCCEEDED(Result))
		{
			UE_LOG(LogDisplayXRSession, Warning, TEXT("DisplayXR Session: %s request failed (%d)"), Kind, (int)Result);
			return false;
		}
		{
			FScopeLock Lock(&RenderingModeLock);
			ApplyPreTableLayout(bMode3D);
		}
		UE_LOG(LogDisplayXRSession, Log, TEXT("DisplayXR Session: %s requested (runtime without a mode table: fixed layout applied)"), Kind);
		// No event follows on such a runtime: the switch is the answer.
		UDisplayXREventsSubsystem::BroadcastDisplayModeChanged(bMode3D);
		return true;
	}

	if (bAlreadyActive)
	{
		// The runtime sends a mode-changed event only for an actual change, so
		// a request for the current mode would get no answer. Answer it here,
		// and still send the hardware state below in case the lens differs.
		// Nothing is left pending: this request has had its answer.
		PendingModeRequest.Store(-1);
		UE_LOG(LogDisplayXRSession, Log, TEXT("DisplayXR Session: %s requested: rendering mode %d is already active"), Kind, ModeIndex);
		UDisplayXREventsSubsystem::BroadcastDisplayModeChanged(bMode3D);
		if (xrRequestDisplayModeFunc)
		{
			xrRequestDisplayModeFunc(Session, bMode3D ? XR_DISPLAY_MODE_3D_DXR : XR_DISPLAY_MODE_2D_DXR);
		}
		return true;
	}

	bool bSent = false;
	PendingModeRequest.Store(bMode3D ? 1 : 0);

	// 1. The rendering mode of that kind: layout, view count and the default
	//    hardware state. This is what turns the game's content 2D or 3D.
	if (ModeIndex >= 0 && xrRequestDisplayRenderingModeFunc)
	{
		const XrResult Result = xrRequestDisplayRenderingModeFunc(Session, (uint32_t)ModeIndex);
		UE_LOG(LogDisplayXRSession, Log, TEXT("DisplayXR Session: %s requested: rendering mode %d (%d); waiting for the runtime's answer"),
			Kind, ModeIndex, (int)Result);
		bSent |= XR_SUCCEEDED(Result);
	}
	else
	{
		UE_LOG(LogDisplayXRSession, Warning, TEXT("DisplayXR Session: %s requested, but the runtime lists no %s rendering mode%s; only the display hardware is switched"),
			Kind, Kind, xrRequestDisplayRenderingModeFunc ? TEXT("") : TEXT(" request function"));
	}

	// 2. The hardware state as well (the lens), as the Unity plug-in does by
	//    default. Sent after the mode request, whose default it then confirms.
	if (xrRequestDisplayModeFunc)
	{
		const XrResult Result = xrRequestDisplayModeFunc(Session, bMode3D ? XR_DISPLAY_MODE_3D_DXR : XR_DISPLAY_MODE_2D_DXR);
		bSent |= XR_SUCCEEDED(Result);
	}

	if (!bSent)
	{
		PendingModeRequest.Store(-1);
	}
	return bSent;
}

bool FDisplayXRSession::CaptureAtlas(const FString& PathPrefixUtf8, bool bProjectionOnly)
{
	if (!xrCaptureAtlasFunc)
	{
		UE_LOG(LogDisplayXRSession, Warning,
			TEXT("DisplayXR Session: xrCaptureAtlasDXR unavailable — capture skipped"));
		return false;
	}
	if (Session == XR_NULL_HANDLE)
	{
		UE_LOG(LogDisplayXRSession, Warning,
			TEXT("DisplayXR Session: no active session — capture skipped"));
		return false;
	}

	XrAtlasCaptureInfoDXR Info = {XR_TYPE_ATLAS_CAPTURE_INFO_DXR};
	Info.next = nullptr;
	Info.stage = bProjectionOnly
		? XR_ATLAS_CAPTURE_STAGE_PROJECTION_ONLY_DXR
		: XR_ATLAS_CAPTURE_STAGE_POST_COMPOSE_DXR;
	// Runtime appends "_atlas_<viewCount>_<cols>x<rows>.png" to pathPrefix
	// (DisplayXR/displayxr-runtime#425). The field is a fixed in-struct char array
	// (it crosses the IPC schema), so truncate to its capacity. The runtime
	// reads it as UTF-8: an ANSI conversion turned every non-ASCII character of
	// the path (user name, project folder) into '?'. The converter is a named
	// local so its buffer plainly outlives the copy.
	const FTCHARToUTF8 PathUtf8(*PathPrefixUtf8);
	FCStringAnsi::Strncpy(Info.pathPrefix, PathUtf8.Get(), XR_ATLAS_CAPTURE_PATH_MAX_DXR);
	if (PathUtf8.Length() >= XR_ATLAS_CAPTURE_PATH_MAX_DXR)
	{
		// Truncated: never hand the runtime a split multi-byte sequence. Drop
		// trailing continuation bytes and the lead byte they belonged to.
		const int32 Len = FCStringAnsi::Strlen(Info.pathPrefix);
		int32 Cut = Len;
		while (Cut > 0 && (((uint8)Info.pathPrefix[Cut - 1]) & 0xC0) == 0x80)
		{
			--Cut;
		}
		if (Cut > 0 && ((uint8)Info.pathPrefix[Cut - 1]) >= 0xC0)
		{
			const uint8 Lead = (uint8)Info.pathPrefix[Cut - 1];
			const int32 SeqLen = Lead >= 0xF0 ? 4 : (Lead >= 0xE0 ? 3 : 2);
			if (Len - (Cut - 1) < SeqLen)
			{
				Info.pathPrefix[Cut - 1] = '\0';
			}
		}
		UE_LOG(LogDisplayXRSession, Warning,
			TEXT("DisplayXR Session: capture path prefix longer than %d bytes (UTF-8) — truncated"),
			XR_ATLAS_CAPTURE_PATH_MAX_DXR - 1);
	}

	const XrResult Result = xrCaptureAtlasFunc(Session, &Info, nullptr);
	if (!XR_SUCCEEDED(Result))
	{
		UE_LOG(LogDisplayXRSession, Warning,
			TEXT("DisplayXR Session: xrCaptureAtlasDXR failed (%d)"), (int)Result);
		return false;
	}
	UE_LOG(LogDisplayXRSession, Log,
		TEXT("DisplayXR Session: atlas capture requested (prefix=%s; runtime appends _atlas_<viewCount>_<cols>x<rows>.png)"),
		*PathPrefixUtf8);
	return true;
}

void FDisplayXRSession::SetTunables(const FDisplayXRTunables& InTunables)
{
	const int32 WriteIdx = 1 - TunablesReadIndex.Load();
	TunablesBuffer[WriteIdx] = InTunables;
	TunablesReadIndex.Store(WriteIdx);
}

FDisplayXRTunables FDisplayXRSession::GetTunables() const
{
	const int32 ReadIdx = TunablesReadIndex.Load();
	return TunablesBuffer[ReadIdx];
}

bool FDisplayXRSession::CreateSessionWithGraphics(void* D3DDevice, void* CommandQueue, void* WindowHandle,
	void* SharedTextureHandle)
{
	if (Session != XR_NULL_HANDLE)
	{
		// Destroy existing bare session to replace with graphics-bound session
		UE_LOG(LogDisplayXRSession, Log, TEXT("DisplayXR Session: Destroying existing session to create one with graphics binding"));

		// Same teardown as after a loss: children first, end a running session
		// (only from STOPPING), destroy, reset the per-session state.
		DestroySession();
	}

	// Every call on a lost instance fails, so say why instead of a bare
	// xrCreateSession error. A new instance (BeginInstanceRecreate) clears it.
	if (bInstanceLost.Load())
	{
		UE_LOG(LogDisplayXRSession, Warning,
			TEXT("DisplayXR Session: the runtime instance was lost (did the DisplayXR service stop?): no session until a new instance is created"));
		return false;
	}

	if (Instance == XR_NULL_HANDLE || !xrGetInstanceProcAddrFunc)
	{
		return false;
	}

	PFN_xrCreateSession xrCreateSessionFunc = nullptr;
	xrGetInstanceProcAddrFunc(Instance, "xrCreateSession",
		(PFN_xrVoidFunction*)&xrCreateSessionFunc);
	if (!xrCreateSessionFunc)
	{
		return false;
	}

	// D3D12 graphics binding (required by the runtime)
	struct XrGraphicsBindingD3D12KHR
	{
		XrStructureType type;
		const void* next;
		void* device;       // ID3D12Device*
		void* queue;        // ID3D12CommandQueue*
	};

	XrGraphicsBindingD3D12KHR D3D12Binding = {};
	D3D12Binding.type = (XrStructureType)XR_TYPE_GRAPHICS_BINDING_D3D12_KHR;
	D3D12Binding.device = D3DDevice;
	D3D12Binding.queue = CommandQueue;

	// Chain Win32 window binding if HWND is available. With SharedTextureHandle
	// set this is the TEXTURE-mode binding: the runtime opens the handle and
	// weaves into that surface, and the HWND is only the display processor's
	// screen-position anchor (never presented to).
	XrWin32WindowBindingCreateInfoDXR Win32Binding = {};
	Win32Binding.type = (XrStructureType)XR_TYPE_WIN32_WINDOW_BINDING_CREATE_INFO_DXR;
	Win32Binding.windowHandle = WindowHandle;
	Win32Binding.sharedTextureHandle = SharedTextureHandle;

	if (WindowHandle)
	{
		D3D12Binding.next = &Win32Binding;
		if (SharedTextureHandle)
		{
			UE_LOG(LogDisplayXRSession, Log,
				TEXT("DisplayXR Session: TEXTURE-mode binding — sharedTextureHandle=%p, phase-anchor HWND=%p"),
				SharedTextureHandle, WindowHandle);
		}
	}

	XrSessionCreateInfo SessionCreateInfo = {XR_TYPE_SESSION_CREATE_INFO};
	SessionCreateInfo.systemId = SystemId;
	SessionCreateInfo.next = &D3D12Binding;

	// Call xrGetD3D12GraphicsRequirementsKHR (required before xrCreateSession)
	{
		typedef struct XrGraphicsRequirementsD3D12KHR
		{
			XrStructureType type;
			void* next;
			int64_t adapterLuid;  // LUID
			int32_t minFeatureLevel; // D3D_FEATURE_LEVEL
		} XrGraphicsRequirementsD3D12KHR;

		typedef XrResult(XRAPI_PTR* PFN_xrGetD3D12GraphicsRequirementsKHR)(
			XrInstance instance, XrSystemId systemId, XrGraphicsRequirementsD3D12KHR* graphicsRequirements);

		PFN_xrGetD3D12GraphicsRequirementsKHR xrGetD3D12GraphicsRequirementsFunc = nullptr;
		xrGetInstanceProcAddrFunc(Instance, "xrGetD3D12GraphicsRequirementsKHR",
			(PFN_xrVoidFunction*)&xrGetD3D12GraphicsRequirementsFunc);

		if (xrGetD3D12GraphicsRequirementsFunc)
		{
			XrGraphicsRequirementsD3D12KHR Reqs = {};
			Reqs.type = (XrStructureType)XR_TYPE_GRAPHICS_REQUIREMENTS_D3D12_KHR;
			xrGetD3D12GraphicsRequirementsFunc(Instance, SystemId, &Reqs);
			UE_LOG(LogDisplayXRSession, Log, TEXT("DisplayXR Session: D3D12 graphics requirements queried (minFeatureLevel=%d)"),
				Reqs.minFeatureLevel);
		}
	}

	UE_LOG(LogDisplayXRSession, Log, TEXT("DisplayXR Session: Creating session with D3D12 device=%p queue=%p hwnd=%p"),
		D3DDevice, CommandQueue, WindowHandle);

	XrResult Result = xrCreateSessionFunc(Instance, &SessionCreateInfo, &Session);
	if (!XR_SUCCEEDED(Result))
	{
		UE_LOG(LogDisplayXRSession, Warning, TEXT("DisplayXR Session: xrCreateSession with graphics failed (%d)"), (int)Result);
		bTextureModeBound = false;
		return false;
	}
	bTextureModeBound = (WindowHandle != nullptr && SharedTextureHandle != nullptr);
	bParkedForRebind.Store(false);
	// A new session (the editor's next play session after a loss): not lost.
	bSessionLost.Store(false);
	bRestartWarming = false;

	// Create reference space
	PFN_xrCreateReferenceSpace xrCreateReferenceSpaceFunc = nullptr;
	xrGetInstanceProcAddrFunc(Instance, "xrCreateReferenceSpace",
		(PFN_xrVoidFunction*)&xrCreateReferenceSpaceFunc);
	if (xrCreateReferenceSpaceFunc)
	{
		XrReferenceSpaceCreateInfo SpaceCreateInfo = {XR_TYPE_REFERENCE_SPACE_CREATE_INFO};
		SpaceCreateInfo.referenceSpaceType = XR_REFERENCE_SPACE_TYPE_LOCAL;
		SpaceCreateInfo.poseInReferenceSpace.orientation = {0, 0, 0, 1};
		SpaceCreateInfo.poseInReferenceSpace.position = {0, 0, 0};
		xrCreateReferenceSpaceFunc(Session, &SpaceCreateInfo, &ViewSpace);
	}

	// Resolve extension function pointers
	xrGetInstanceProcAddrFunc(Instance, "xrRequestDisplayModeDXR",
		(PFN_xrVoidFunction*)&xrRequestDisplayModeFunc);
	xrGetInstanceProcAddrFunc(Instance, "xrRequestDisplayRenderingModeDXR",
		(PFN_xrVoidFunction*)&xrRequestDisplayRenderingModeFunc);
	xrGetInstanceProcAddrFunc(Instance, "xrEnumerateDisplayRenderingModesDXR",
		(PFN_xrVoidFunction*)&xrEnumerateDisplayRenderingModesFunc);
	xrGetInstanceProcAddrFunc(Instance, "xrCaptureAtlasDXR",
		(PFN_xrVoidFunction*)&xrCaptureAtlasFunc);

	QueryRenderingModes();

	CreateHandTrackers();
	Controllers->OnSessionCreated(Session);

	UE_LOG(LogDisplayXRSession, Log, TEXT("DisplayXR Session: Session created with graphics binding"));

	// Begin the session and warm it to FOCUSED synchronously, on the game thread,
	// BEFORE the compositor thread starts its free-running frame loop.
	//
	// Per the runtime's CTS-compliant session-state contract (#33): a graphics
	// session stays at READY through xrBeginSession; the FIRST xrBeginFrame fires
	// READY->SYNCHRONIZED, and a subsequent xrPollEvent then walks
	// SYNCHRONIZED->VISIBLE->FOCUSED (the native compositor reports
	// visible/focused = true). So reaching FOCUSED needs a running frame loop AND
	// polling. We pump a few empty frames + polls here so the session is already
	// FOCUSED (xrWaitFrame -> shouldRender=true) by the time the compositor thread
	// takes over — restoring the clean frame-1 handshake. Reaching FOCUSED *late*,
	// after the compositor loop has started submitting empty frames, livelocks the
	// 3-thread image handshake, so it must happen up front, here.
	{
		if (!xrPollEventFunc)
		{
			xrGetInstanceProcAddrFunc(Instance, "xrPollEvent", (PFN_xrVoidFunction*)&xrPollEventFunc);
		}
		PFN_xrBeginSession xrBeginSessionFunc = nullptr;
		xrGetInstanceProcAddrFunc(Instance, "xrBeginSession", (PFN_xrVoidFunction*)&xrBeginSessionFunc);
		PFN_xrWaitFrame xrWaitFrameFunc = nullptr;
		xrGetInstanceProcAddrFunc(Instance, "xrWaitFrame", (PFN_xrVoidFunction*)&xrWaitFrameFunc);
		PFN_xrBeginFrame xrBeginFrameFunc = nullptr;
		xrGetInstanceProcAddrFunc(Instance, "xrBeginFrame", (PFN_xrVoidFunction*)&xrBeginFrameFunc);
		PFN_xrEndFrame xrEndFrameFunc = nullptr;
		xrGetInstanceProcAddrFunc(Instance, "xrEndFrame", (PFN_xrVoidFunction*)&xrEndFrameFunc);

		// 1. Drain events until READY, then xrBeginSession.
		bool bBegan = false;
		// The index of the last rendering-mode event these loops drain (they do
		// not hand events to PumpEvents). Authoritative over isActive, which the
		// service can still report as the old mode right after a change.
		int32 LastModeEventIndex = INDEX_NONE;
		if (xrPollEventFunc && xrBeginSessionFunc)
		{
			for (int i = 0; i < 100 && !bBegan; i++)
			{
				XrEventDataBuffer EventData = {XR_TYPE_EVENT_DATA_BUFFER};
				if (!XR_SUCCEEDED(xrPollEventFunc(Instance, &EventData)))
				{
					break;
				}
				if (EventData.type == (XrStructureType)XR_TYPE_EVENT_DATA_RENDERING_MODE_CHANGED_DXR)
				{
					LastModeEventIndex = (int32)((const XrEventDataRenderingModeChangedDXR*)&EventData)->currentModeIndex;
				}
				if (EventData.type == XR_TYPE_EVENT_DATA_SESSION_STATE_CHANGED)
				{
					auto* SC = (XrEventDataSessionStateChanged*)&EventData;
					SessionState.Store(SC->state);
					if (SC->state == XR_SESSION_STATE_READY)
					{
						XrSessionBeginInfo BeginInfo = {XR_TYPE_SESSION_BEGIN_INFO};
						// Fixed for the session's lifetime, and it is what caps
						// our submitted view count at 2 — see
						// DisplayXRMaxSubmittedViews (DisplayXRSession.h).
						BeginInfo.primaryViewConfigurationType = XR_VIEW_CONFIGURATION_TYPE_PRIMARY_STEREO;
						XrResult BeginResult = xrBeginSessionFunc(Session, &BeginInfo);
						if (XR_SUCCEEDED(BeginResult))
						{
							bBegan = true;
						}
						else
						{
							UE_LOG(LogDisplayXRSession, Warning, TEXT("DisplayXR Session: xrBeginSession failed (%d)"), (int)BeginResult);
						}
					}
				}
			}
		}

		// 2. Warm to FOCUSED by pumping empty frames + draining events. Bounded so
		//    a runtime that never focuses cannot hang session setup.
		if (bBegan && xrWaitFrameFunc && xrBeginFrameFunc && xrEndFrameFunc && xrPollEventFunc)
		{
			for (int i = 0; i < 60; i++)
			{
				// VISIBLE is enough: shouldRender is true once visible, so content
				// renders even if the workspace hasn't granted input focus yet; the
				// compositor-thread pump advances VISIBLE->FOCUSED afterwards.
				const XrSessionState s = SessionState.Load();
				if (s == XR_SESSION_STATE_VISIBLE || s == XR_SESSION_STATE_FOCUSED) break;

				XrFrameWaitInfo WI = {XR_TYPE_FRAME_WAIT_INFO};
				XrFrameState FS = {XR_TYPE_FRAME_STATE};
				if (!XR_SUCCEEDED(xrWaitFrameFunc(Session, &WI, &FS)))
				{
					continue;
				}
				XrFrameBeginInfo BI = {XR_TYPE_FRAME_BEGIN_INFO};
				if (!XR_SUCCEEDED(xrBeginFrameFunc(Session, &BI)))
				{
					continue;
				}
				// Empty (0-layer) frame — legal; no swapchain exists yet. The first
				// xrBeginFrame above fired READY->SYNCHRONIZED; the poll below then
				// advances toward FOCUSED.
				XrFrameEndInfo EI = {XR_TYPE_FRAME_END_INFO};
				EI.displayTime = FS.predictedDisplayTime;
				EI.environmentBlendMode = XR_ENVIRONMENT_BLEND_MODE_OPAQUE;
				xrEndFrameFunc(Session, &EI);

				XrEventDataBuffer EventData = {XR_TYPE_EVENT_DATA_BUFFER};
				// NB: drain on == XR_SUCCESS, NOT XR_SUCCEEDED — xrPollEvent returns
				// XR_EVENT_UNAVAILABLE (a POSITIVE/"succeeded" code) when the queue is
				// empty, so XR_SUCCEEDED would spin forever.
				while (xrPollEventFunc(Instance, &EventData) == XR_SUCCESS)
				{
					if (EventData.type == XR_TYPE_EVENT_DATA_SESSION_STATE_CHANGED)
					{
						SessionState.Store(((XrEventDataSessionStateChanged*)&EventData)->state);
					}
					else if (EventData.type == (XrStructureType)XR_TYPE_EVENT_DATA_RENDERING_MODE_CHANGED_DXR)
					{
						LastModeEventIndex = (int32)((const XrEventDataRenderingModeChangedDXR*)&EventData)->currentModeIndex;
					}
					EventData = {XR_TYPE_EVENT_DATA_BUFFER};
				}
			}
		}

		if (bBegan)
		{
			// The begin/warm-up loops above do not hand events to PumpEvents, so
			// a mode change at begin (the runtime's floor, a workspace that
			// already chose a mode) is applied here: the last such event's
			// index if one came, else the mode the runtime reports active.
			RefreshRenderingModes(LastModeEventIndex, TEXT("Active mode after session begin"));
			bSessionRunning.Store(true);
			UE_LOG(LogDisplayXRSession, Log, TEXT("DisplayXR Session: Session running (warmed to state %d)"), (int)SessionState.Load());
			const XrSessionState Warmed = SessionState.Load();
			if (Warmed != XR_SESSION_STATE_VISIBLE && Warmed != XR_SESSION_STATE_FOCUSED)
			{
				// Non-fatal: the compositor-thread PumpEvents() keeps advancing the
				// state; the first few frames may be empty until VISIBLE is reached.
				UE_LOG(LogDisplayXRSession, Warning, TEXT("DisplayXR Session: warmup did not reach VISIBLE (state %d); relying on compositor-thread poll"), (int)Warmed);
			}
		}
		else
		{
			UE_LOG(LogDisplayXRSession, Warning, TEXT("DisplayXR Session: READY not posted; session not begun"));
		}
	}

	return true;
}

// =============================================================================
// Compositor-thread event pump (lifecycle: STOPPING, focus/visibility changes)
// =============================================================================
void FDisplayXRSession::PumpEvents()
{
	if (Instance == XR_NULL_HANDLE || Session == XR_NULL_HANDLE || !xrGetInstanceProcAddrFunc)
	{
		return;
	}
	if (!xrPollEventFunc)
	{
		xrGetInstanceProcAddrFunc(Instance, "xrPollEvent", (PFN_xrVoidFunction*)&xrPollEventFunc);
		if (!xrPollEventFunc)
		{
			return;
		}
	}

	// NB: drain on == XR_SUCCESS, NOT XR_SUCCEEDED — xrPollEvent returns
	// XR_EVENT_UNAVAILABLE (a POSITIVE/"succeeded" code) when the queue is empty,
	// so XR_SUCCEEDED would spin this thread forever.
	XrEventDataBuffer EventData = {XR_TYPE_EVENT_DATA_BUFFER};
	XrResult PollResult = XR_SUCCESS;
	while ((PollResult = xrPollEventFunc(Instance, &EventData)) == XR_SUCCESS)
	{
		if (EventData.type == XR_TYPE_EVENT_DATA_SESSION_STATE_CHANGED)
		{
			auto* SC = (XrEventDataSessionStateChanged*)&EventData;
			SessionState.Store(SC->state);
			UE_LOG(LogDisplayXRSession, Log, TEXT("DisplayXR Session: session state -> %d"), (int)SC->state);

			if (SC->state == XR_SESSION_STATE_STOPPING)
			{
				// End the session and park the compositor loop. The runtime then
				// posts IDLE and either EXITING (it asked the app to exit: the
				// shell's close, the window's close) or READY (begin again,
				// below). xrDestroySession happens in Shutdown() on the game
				// thread, serialized after StopCompositorThread() joins this
				// thread.
				if (!xrEndSessionFunc)
				{
					xrGetInstanceProcAddrFunc(Instance, "xrEndSession", (PFN_xrVoidFunction*)&xrEndSessionFunc);
				}
				XrResult EndResult = XR_ERROR_FUNCTION_UNSUPPORTED;
				if (xrEndSessionFunc)
				{
					EndResult = xrEndSessionFunc(Session);
				}
				bSessionRunning.Store(false);
				bRestartWarming = false;
				UE_LOG(LogDisplayXRSession, Log, TEXT("DisplayXR Session: STOPPING — session ended (%d), frame loop parked"), (int)EndResult);
			}
			else if (SC->state == XR_SESSION_STATE_READY)
			{
				// READY after a stop: the runtime wants the session running
				// again (OpenXR: READY -> xrBeginSession). The first READY,
				// right after xrCreateSession, is drained and begun by
				// CreateSessionWithGraphics before this thread exists, so this
				// is only ever a restart. Begun here, on the thread that owns
				// the frame calls; the frame loop stays parked and submits empty
				// frames until the state reaches VISIBLE (IsRestartWarming), as
				// the warm-up at session creation does, so the image handshake
				// starts clean.
				if (!bSessionRunning.Load() && !bRestartWarming && !bExitRequested && !bSessionLost.Load())
				{
					PFN_xrBeginSession BeginSessionFunc = nullptr;
					xrGetInstanceProcAddrFunc(Instance, "xrBeginSession", (PFN_xrVoidFunction*)&BeginSessionFunc);
					XrSessionBeginInfo BeginInfo = {XR_TYPE_SESSION_BEGIN_INFO};
					// The same type as the first begin (CreateSessionWithGraphics);
					// see DisplayXRMaxSubmittedViews.
					BeginInfo.primaryViewConfigurationType = XR_VIEW_CONFIGURATION_TYPE_PRIMARY_STEREO;
					const XrResult BeginResult = BeginSessionFunc
						? BeginSessionFunc(Session, &BeginInfo) : XR_ERROR_FUNCTION_UNSUPPORTED;
					if (XR_SUCCEEDED(BeginResult))
					{
						bRestartWarming = true;
						RestartWarmFramesLeft = 60;
						UE_LOG(LogDisplayXRSession, Log, TEXT("DisplayXR Session: READY — session begun again, warming up"));
					}
					else
					{
						UE_LOG(LogDisplayXRSession, Warning, TEXT("DisplayXR Session: READY — xrBeginSession failed (%d); frame loop stays parked"), (int)BeginResult);
					}
				}
			}
			else if (SC->state == XR_SESSION_STATE_VISIBLE || SC->state == XR_SESSION_STATE_FOCUSED)
			{
				// A restarted session is warm: hand the frame loop back to UE.
				if (bRestartWarming)
				{
					bRestartWarming = false;
					bSessionRunning.Store(true);
					UE_LOG(LogDisplayXRSession, Log, TEXT("DisplayXR Session: session running again (state %d)"), (int)SC->state);
				}
			}
			else if (SC->state == XR_SESSION_STATE_LOSS_PENDING)
			{
				// The session is being lost (in-process: the compositor's
				// display device was removed or reset). OpenXR: destroy it.
				// Done on the game thread once the compositor is gone
				// (FDisplayXRDevice); until then the frame loop stays parked.
				MarkSessionLost(TEXT("LOSS_PENDING"));
			}
			else if (SC->state == XR_SESSION_STATE_EXITING)
			{
				// The runtime asked the app to terminate (shell close drives
				// EXIT_REQUEST -> STOPPING -> EXITING; xrEndSession above queues
				// EXITING because the runtime set sess->exiting). End state
				// reached: request UE engine shutdown so the PROCESS actually
				// exits, instead of spinning a parked, session-less frame loop
				// forever (the teardown "hang"). Guarded to request exit once.
				bSessionRunning.Store(false);
				bRestartWarming = false;
				if (!bExitRequested)
				{
					bExitRequested = true;
					UE_LOG(LogDisplayXRSession, Log, TEXT("DisplayXR Session: EXITING - requesting app exit"));
					FPlatformMisc::RequestExit(false);
				}
			}
		}
		else if (EventData.type == XR_TYPE_EVENT_DATA_INTERACTION_PROFILE_CHANGED)
		{
			// Re-queried on the game thread at the next action sync.
			Controllers->NotifyInteractionProfileChanged();
		}
		else if (EventData.type == (XrStructureType)XR_TYPE_EVENT_DATA_RENDERING_MODE_CHANGED_DXR)
		{
			// A 2D/3D switch, ours or from outside the game (the V key, the
			// shell, the Dashboard, the runtime's floor at session begin):
			// follow it so the device stops using a stale tile layout. No
			// swapchain rebuild: the runtime sizes for every mode up front.
			const auto* RM = (const XrEventDataRenderingModeChangedDXR*)&EventData;
			UE_LOG(LogDisplayXRSession, Log, TEXT("DisplayXR Session: rendering mode changed %u -> %u"),
				RM->previousModeIndex, RM->currentModeIndex);
			RefreshRenderingModes((int32)RM->currentModeIndex, TEXT("Following the runtime's mode change"));

			// Tell the game (any 2D/3D change, its own request or not).
			bool bKnown = false;
			bool bNow3D = false;
			{
				FScopeLock Lock(&RenderingModeLock);
				if (const XrDisplayRenderingModeInfoDXR* M = FindModeByIndex(RenderingModes, (int32)RM->currentModeIndex))
				{
					bKnown = true;
					bNow3D = M->hardwareDisplay3D && M->viewCount >= 2;
				}
			}
			if (bKnown)
			{
				// CompareExchange: a request the game makes meanwhile stays pending.
				int32 Answered = bNow3D ? 1 : 0;
				PendingModeRequest.CompareExchange(Answered, -1);
				UDisplayXREventsSubsystem::BroadcastDisplayModeChanged(bNow3D);
			}
		}
		else if (EventData.type == (XrStructureType)XR_TYPE_EVENT_DATA_DISPLAY_MODE_REQUEST_DENIED_DXR)
		{
			// The only answer a denied request gets (v17): the runtime does not
			// queue it for later. One RequestDisplayMode can send two calls and
			// so get two denials, and an earlier request's denial can arrive
			// after the game has asked again. The kind comes from the event
			// itself, and the game hears only about the request still pending
			// (the latest), once.
			const auto* DE = (const XrEventDataDisplayModeRequestDeniedDXR*)&EventData;
			const EDisplayXRModeDenialReason Reason = UDisplayXREventsSubsystem::ReasonFromRuntime((int32)DE->reason);
			UE_LOG(LogDisplayXRSession, Warning, TEXT("DisplayXR Session: display mode request denied: %s (mode %d, hardware %d)"),
				*UEnum::GetValueAsString(Reason), (int32)DE->requestedModeIndex, DE->requestedHardware3D);
			int32 DeniedKind = -1;
			if (DE->requestedHardware3D >= 0)
			{
				DeniedKind = DE->requestedHardware3D != 0 ? 1 : 0;
			}
			else if (DE->requestedModeIndex != XR_DISPLAY_MODE_INDEX_NONE_DXR)
			{
				FScopeLock Lock(&RenderingModeLock);
				if (const XrDisplayRenderingModeInfoDXR* M = FindModeByIndex(RenderingModes, (int32)DE->requestedModeIndex))
				{
					DeniedKind = (M->hardwareDisplay3D && M->viewCount >= 2) ? 1 : 0;
				}
			}
			int32 Expected = DeniedKind;
			if (DeniedKind >= 0 && PendingModeRequest.CompareExchange(Expected, -1))
			{
				UDisplayXREventsSubsystem::BroadcastDisplayModeRequestDenied(DeniedKind == 1, Reason);
			}
		}
		else if (EventData.type == (XrStructureType)XR_TYPE_EVENT_DATA_HARDWARE_DISPLAY_STATE_CHANGED_DXR)
		{
			// The physical lens state, NOT our rendering mode: under the service
			// another app can flip the lens (or leave, which drops it to 2D)
			// while this session's mode is unchanged, and the runtime composes
			// our atlas for whatever the lens does. The layout follows only the
			// rendering mode (the event above, whose index is authoritative).
			// Re-enumerating here also raced that event: right after a mode
			// change the service can still report the OLD mode as isActive,
			// which undid the switch until the next one.
			const auto* HS = (const XrEventDataHardwareDisplayStateChangedDXR*)&EventData;
			UE_LOG(LogDisplayXRSession, Log, TEXT("DisplayXR Session: display hardware is now in %s (the tile layout follows the rendering mode, not this)"),
				HS->hardwareDisplay3D ? TEXT("3D") : TEXT("2D"));
			// The hardware part of our own request took: nothing is pending.
			int32 Answered = HS->hardwareDisplay3D ? 1 : 0;
			PendingModeRequest.CompareExchange(Answered, -1);
		}
		else if (EventData.type == XR_TYPE_EVENT_DATA_INSTANCE_LOSS_PENDING)
		{
			// The instance is going away, and the session with it.
			MarkSessionLost(TEXT("instance loss pending"), /*bInstance=*/true);
		}
		EventData = {XR_TYPE_EVENT_DATA_BUFFER};
	}

	// The runtime's IPC client posts no loss event when the service dies: every
	// call, this one included, returns XR_ERROR_INSTANCE_LOST.
	if (PollResult == XR_ERROR_INSTANCE_LOST)
	{
		MarkSessionLost(TEXT("xrPollEvent: XR_ERROR_INSTANCE_LOST"), /*bInstance=*/true);
	}
}

void FDisplayXRSession::OnRestartWarmFrame()
{
	if (bRestartWarming && --RestartWarmFramesLeft <= 0)
	{
		// As at session creation: non-fatal, the poll keeps advancing the state
		// and the first frames may be empty until VISIBLE.
		bRestartWarming = false;
		bSessionRunning.Store(true);
		UE_LOG(LogDisplayXRSession, Warning,
			TEXT("DisplayXR Session: restarted session did not reach VISIBLE (state %d); running anyway, relying on the compositor-thread poll"),
			(int)SessionState.Load());
	}
}

void FDisplayXRSession::MarkSessionLost(const TCHAR* Why, bool bInstance)
{
	if (bInstance)
	{
		bInstanceLost.Store(true);
	}
	bSessionRunning.Store(false);
	bRestartWarming = false;
	if (!bSessionLost.Exchange(true))
	{
		UE_LOG(LogDisplayXRSession, Warning,
			TEXT("DisplayXR Session: session lost (%s) — frame loop parked; the device falls back to 2D"), Why);
	}
}

bool FDisplayXRSession::BeginInstanceRecreate()
{
	check(IsInGameThread());
	if (!bActive || !xrGetInstanceProcAddrFunc || InstanceRecreate.IsValid())
	{
		return false;
	}

	// A session a failed start left behind (created, never begun) goes first.
	DestroySession();

	// Then the old instance's action set, as in Shutdown. From here until the
	// new instance is adopted the session has no instance and no function
	// resolved from the old one, so every call site returns before the runtime.
	const XrInstance OldInstance = Instance;
	if (OldInstance != XR_NULL_HANDLE)
	{
		Controllers->OnInstanceDestroying();
	}
	Instance = XR_NULL_HANDLE;
	SystemId = XR_NULL_SYSTEM_ID;
	xrRequestDisplayModeFunc = nullptr;
	xrRequestDisplayRenderingModeFunc = nullptr;
	xrEnumerateDisplayRenderingModesFunc = nullptr;
	xrCaptureAtlasFunc = nullptr;
	xrPollEventFunc = nullptr;
	xrEndSessionFunc = nullptr;
	xrLocateViewsFunc = nullptr;
	xrCreateHandTrackerFunc = nullptr;
	xrDestroyHandTrackerFunc = nullptr;
	xrLocateHandJointsFunc = nullptr;

	// The worker gets copies, never this object (see Shutdown).
	const PFN_xrGetInstanceProcAddr GetProcAddr = xrGetInstanceProcAddrFunc;
	InstanceRecreate = Async(EAsyncExecution::Thread, [GetProcAddr, OldInstance]()
	{
		// Destroy first: the runtime keeps one live instance per process.
		if (OldInstance != XR_NULL_HANDLE)
		{
			PFN_xrDestroyInstance DestroyInstanceFunc = nullptr;
			GetProcAddr(OldInstance, "xrDestroyInstance", (PFN_xrVoidFunction*)&DestroyInstanceFunc);
			const XrResult DestroyResult = DestroyInstanceFunc ? DestroyInstanceFunc(OldInstance) : XR_ERROR_FUNCTION_UNSUPPORTED;
			UE_LOG(LogDisplayXRSession, Log, TEXT("DisplayXR Session: old instance destroyed (%d)"), (int)DestroyResult);
		}
		FCreatedInstance Created;
		if (!CreateInstanceAndSystem(GetProcAddr, Created))
		{
			Created = FCreatedInstance();
		}
		return Created;
	});
	UE_LOG(LogDisplayXRSession, Log, TEXT("DisplayXR Session: creating a new instance on a worker thread"));
	return true;
}

FDisplayXRSession::EInstanceRecreate FDisplayXRSession::PollInstanceRecreate()
{
	check(IsInGameThread());
	if (!InstanceRecreate.IsValid())
	{
		return EInstanceRecreate::Idle;
	}
	if (!InstanceRecreate.IsReady())
	{
		return EInstanceRecreate::Running;
	}

	const FCreatedInstance Created = InstanceRecreate.Consume();
	if (Created.Instance == XR_NULL_HANDLE)
	{
		return EInstanceRecreate::Failed;
	}

	AdoptInstance(Created);
	// The runtime picked its display again: read what it reports now. The
	// worst-case atlas is measured again by the next session's mode table.
	QueryDisplayInfo();
	MaxAtlasW = 0;
	MaxAtlasH = 0;
	bInstanceLost.Store(false);
	UE_LOG(LogDisplayXRSession, Log, TEXT("DisplayXR Session: new instance in place (display %d x %d px)"),
		DisplayInfo.DisplayPixelWidth, DisplayInfo.DisplayPixelHeight);
	return EInstanceRecreate::Ready;
}

void FDisplayXRSession::SetSceneTransform(const FTransform& InTransform, bool bEnabled)
{
	const int32 WriteIdx = 1 - SceneTransformReadIndex.Load();
	FSceneTransformData& ST = SceneTransformBuffer[WriteIdx];
	ST.Position = InTransform.GetLocation();
	ST.Orientation = InTransform.GetRotation();
	ST.Scale = InTransform.GetScale3D();
	ST.bEnabled = bEnabled;
	SceneTransformReadIndex.Store(WriteIdx);
}

void FDisplayXRSession::GetSceneTransform(FVector& OutPosition, FQuat& OutOrientation, bool& bOutEnabled) const
{
	const int32 ReadIdx = SceneTransformReadIndex.Load();
	const FSceneTransformData& ST = SceneTransformBuffer[ReadIdx];
	OutPosition = ST.Position;
	OutOrientation = ST.Orientation;
	bOutEnabled = ST.bEnabled;
}

// =============================================================================
// XR_EXT_hand_tracking
// =============================================================================

bool FDisplayXRSession::CreateHandTrackers()
{
	if (bHandTrackersCreated)
	{
		return true;
	}
	if (!bHasHandTracking || !bSystemSupportsHandTracking || Session == XR_NULL_HANDLE)
	{
		return false;
	}

	if (!xrCreateHandTrackerFunc || !xrDestroyHandTrackerFunc || !xrLocateHandJointsFunc)
	{
		xrGetInstanceProcAddrFunc(Instance, "xrCreateHandTrackerEXT",
			(PFN_xrVoidFunction*)&xrCreateHandTrackerFunc);
		xrGetInstanceProcAddrFunc(Instance, "xrDestroyHandTrackerEXT",
			(PFN_xrVoidFunction*)&xrDestroyHandTrackerFunc);
		xrGetInstanceProcAddrFunc(Instance, "xrLocateHandJointsEXT",
			(PFN_xrVoidFunction*)&xrLocateHandJointsFunc);
		if (!xrCreateHandTrackerFunc || !xrDestroyHandTrackerFunc || !xrLocateHandJointsFunc)
		{
			UE_LOG(LogDisplayXRSession, Warning,
				TEXT("DisplayXR Session: %s enabled but its entry points did not resolve — no hand tracking"),
				TEXT(XR_EXT_HAND_TRACKING_EXTENSION_NAME));
			return false;
		}
	}

	for (int32 Hand = 0; Hand < 2; ++Hand)
	{
		XrHandTrackerCreateInfoEXT CreateInfo = {XR_TYPE_HAND_TRACKER_CREATE_INFO_EXT};
		CreateInfo.hand = Hand == 0 ? XR_HAND_LEFT_EXT : XR_HAND_RIGHT_EXT;
		CreateInfo.handJointSet = XR_HAND_JOINT_SET_DEFAULT_EXT;
		const XrResult Result = xrCreateHandTrackerFunc(Session, &CreateInfo, &HandTrackers[Hand]);
		if (XR_FAILED(Result))
		{
			UE_LOG(LogDisplayXRSession, Warning,
				TEXT("DisplayXR Session: xrCreateHandTrackerEXT(%s) failed (%d) — no hand tracking"),
				Hand == 0 ? TEXT("left") : TEXT("right"), (int)Result);
			HandTrackers[Hand] = XR_NULL_HANDLE;
			DestroyHandTrackers();
			return false;
		}
	}

	bHandTrackersCreated = true;
	UE_LOG(LogDisplayXRSession, Log,
		TEXT("DisplayXR Session: hand trackers created (left + right, default joint set, %d joints each)"),
		(int)XR_HAND_JOINT_COUNT_EXT);
	return true;
}

void FDisplayXRSession::DestroyHandTrackers()
{
	for (int32 Hand = 0; Hand < 2; ++Hand)
	{
		if (HandTrackers[Hand] != XR_NULL_HANDLE && xrDestroyHandTrackerFunc)
		{
			xrDestroyHandTrackerFunc(HandTrackers[Hand]);
		}
		HandTrackers[Hand] = XR_NULL_HANDLE;
	}
	if (bHandTrackersCreated)
	{
		UE_LOG(LogDisplayXRSession, Log, TEXT("DisplayXR Session: hand trackers destroyed"));
	}
	bHandTrackersCreated = false;

	// Publish an inactive, never-tracked snapshot so consumers stop reporting
	// the last joints of a session that no longer exists.
	const int32 WriteIdx = 1 - HandsReadIndex.Load();
	HandsBuffer[WriteIdx] = FHandsSnapshot();
	HandsBuffer[WriteIdx].Hands[0].Generation = ++HandGeneration;
	HandsBuffer[WriteIdx].Hands[1].Generation = HandGeneration;
	HandsReadIndex.Store(WriteIdx);
}

void FDisplayXRSession::LocateHandJoints()
{
	if (!bHandTrackersCreated || !xrLocateHandJointsFunc || ViewSpace == XR_NULL_HANDLE)
	{
		return;
	}
	// Same parking rule as LocateViews: a zombie window binding returns garbage.
	if (bParkedForRebind.Load())
	{
		return;
	}
	// No frame yet: xrWaitFrame has not published a display time, and a
	// locate at t=0 is XR_ERROR_TIME_INVALID.
	const XrTime DisplayTime = (XrTime)PredictedDisplayTime.Load();
	if (DisplayTime == 0)
	{
		return;
	}

	// Preferred (runtime XR_DXR_view_rig spec >= 4, #2189): chain the rig the
	// view locate just used and get the joints back in the RIG frame — the
	// frame the views are in, canvas centre and scale included. Nothing is
	// left for the plugin to derive.
	//
	// Why the old rebase below is wrong on an off-centre canvas: once a view
	// locate chains a rig, the runtime reports displayPlanePose as the rig pose
	// (identity here), and a display-plane-relative (RIG_LOCAL) hand source
	// lands in LOCAL on the rig's image of the PHYSICAL display centre, which
	// sits -m2v * canvasCentre from the rig origin, while the hand itself stays
	// in physical metres. inv(displayPlanePose) o joint then keeps that
	// m2v-scaled offset (about 0.5 m for a window 3.5 cm off centre at m2v 15),
	// and the hands land off-screen.
	const void* RigChain = nullptr;
	if (bHasViewRig && dxr_pose::RuntimeLocatesRigScopedHandJoints(ViewRigExtensionVersion))
	{
		if (LastLocatedRig == ELocatedRig::Display)
		{
			RigChain = &LastDisplayRig;
		}
		else if (LastLocatedRig == ELocatedRig::Camera)
		{
			RigChain = &LastCameraRig;
		}
	}
	const bool bRigFrame = RigChain != nullptr;

	// Fallback (older runtime, or no successful view locate yet): rebase from
	// LOCAL into display-plane space (see FDisplayXRHandSample). Right only for
	// a canvas centred on the display. Without the raw channel the plane is
	// unknown and identity is the best available guess — the same fallback the
	// cube reference takes.
	const FDisplayXRRigRaw Raw = GetRigRaw();
	const XrPosef PlaneInverse = dxr_pose::PoseInverse(
		(!bRigFrame && Raw.bValid) ? Raw.DisplayPlanePose : dxr_pose::PoseIdentity());

	const int32 ReadIdx = HandsReadIndex.Load();
	const int32 WriteIdx = 1 - ReadIdx;
	const FHandsSnapshot& Prev = HandsBuffer[ReadIdx];
	FHandsSnapshot& Next = HandsBuffer[WriteIdx];
	++HandGeneration;

	for (int32 Hand = 0; Hand < 2; ++Hand)
	{
		FDisplayXRHandSample& S = Next.Hands[Hand];
		// Carry the last good joints forward; only bActive says whether this
		// frame refreshed them.
		S = Prev.Hands[Hand];
		S.Generation = HandGeneration;
		S.bActive = false;

		XrHandJointsLocateInfoEXT LocateInfo = {XR_TYPE_HAND_JOINTS_LOCATE_INFO_EXT};
		// Same base space as the view locate: the runtime takes the rig pose in
		// the joint locate's base space.
		LocateInfo.next = RigChain;
		LocateInfo.baseSpace = ViewSpace;
		LocateInfo.time = DisplayTime;

		XrHandJointLocationEXT JointLocations[XR_HAND_JOINT_COUNT_EXT];
		XrHandJointLocationsEXT Locations = {XR_TYPE_HAND_JOINT_LOCATIONS_EXT};
		Locations.jointCount = XR_HAND_JOINT_COUNT_EXT;
		Locations.jointLocations = JointLocations;

		const XrResult Result = xrLocateHandJointsFunc(HandTrackers[Hand], &LocateInfo, &Locations);
		if (XR_FAILED(Result))
		{
			static int32 FailCount = 0;
			if (++FailCount <= 3 || FailCount % 300 == 0)
			{
				UE_LOG(LogDisplayXRSession, Warning,
					TEXT("DisplayXR Session: xrLocateHandJointsEXT(%s) failed #%d (%d)"),
					Hand == 0 ? TEXT("left") : TEXT("right"), FailCount, (int)Result);
			}
			continue;
		}
		if (Locations.isActive != XR_TRUE)
		{
			continue;
		}

		S.bActive = true;
		S.bEverActive = true;
		S.bRigFrame = bRigFrame;
		for (int32 J = 0; J < XR_HAND_JOINT_COUNT_EXT; ++J)
		{
			S.Joints[J].Pose = dxr_pose::PoseMul(PlaneInverse, JointLocations[J].pose);
			S.Joints[J].Radius = JointLocations[J].radius;
			S.Joints[J].Flags = JointLocations[J].locationFlags;
		}
	}
	HandsReadIndex.Store(WriteIdx);

	// Throttled progress line (first three, then every ~5 s at 60 fps).
	static int32 LocateCount = 0;
	++LocateCount;
	if (LocateCount <= 3 || LocateCount % 300 == 0)
	{
		const XrPosef& LW = Next.Hands[0].Joints[XR_HAND_JOINT_WRIST_EXT].Pose;
		const XrPosef& RW = Next.Hands[1].Joints[XR_HAND_JOINT_WRIST_EXT].Pose;
		UE_LOG(LogDisplayXRSession, Log,
			TEXT("HandJoints #%d: frame=%s L(active=%d wrist %.3f,%.3f,%.3f) R(active=%d wrist %.3f,%.3f,%.3f) [%s]"),
			LocateCount,
			bRigFrame ? TEXT("rig") : (Raw.bValid ? TEXT("plane") : TEXT("local")),
			Next.Hands[0].bActive ? 1 : 0, LW.position.x, LW.position.y, LW.position.z,
			Next.Hands[1].bActive ? 1 : 0, RW.position.x, RW.position.y, RW.position.z,
			bRigFrame ? TEXT("rig-local m, canvas-centred") : TEXT("display-plane m"));
	}
}

void FDisplayXRSession::SyncControllers()
{
	if (!Controllers->IsAttached() || ViewSpace == XR_NULL_HANDLE || bParkedForRebind.Load())
	{
		return;
	}
	const XrTime DisplayTime = (XrTime)PredictedDisplayTime.Load();
	if (DisplayTime == 0)
	{
		return;
	}

	// Default: the located pose as-is. The runtime maps action spaces into the
	// frame of the latest view locate's rig itself: a glass-registered device
	// (RIG_LOCAL_PHYSICAL, input-provider-discovery.md section 4b.4a) comes
	// back in the rig frame, glass scale included; a display-relative one
	// (RIG_LOCAL, section 4b.4) on the rig's display plane, metric. Applying
	// the rig's gain here as well would scale a stylus twice. Opt-in (CVar 1):
	// the hand-joint gain about that plane (dxr_pose::ControllerRigMapping), for
	// a display-relative device on a runtime that does not register it to the
	// glass. Canvas height: the runtime's resolved canvas, else the display.
	dxr_pose::ControllerRigMapping Mapping = dxr_pose::ControllerRigMappingIdentity();
	if (CVarDisplayXRControllersRigMapping.GetValueOnGameThread() != 0)
	{
		const FDisplayXRRigRaw Raw = GetRigRaw();
		const float CanvasH = (Raw.bValid && Raw.CanvasHeightMeters > 0.0f)
			? Raw.CanvasHeightMeters
			: DisplayInfo.DisplayHeightMeters;
		if (LastLocatedRig == ELocatedRig::Display)
		{
			Mapping = dxr_pose::ControllerRigMappingForDisplayRig(LastDisplayRig.pose,
				LastDisplayRig.perspectiveFactor, LastDisplayRig.virtualDisplayHeight, CanvasH);
		}
		else if (LastLocatedRig == ELocatedRig::Camera)
		{
			Mapping = dxr_pose::ControllerRigMappingForCameraRig(LastCameraRig.pose,
				LastCameraRig.convergenceDiopters, LastCameraRig.verticalFov, CanvasH);
		}
	}
	Controllers->SyncAndLocate(ViewSpace, DisplayTime, Mapping);
}

void FDisplayXRSession::GetHandSample(int32 HandIndex, FDisplayXRHandSample& Out) const
{
	if (HandIndex < 0 || HandIndex > 1)
	{
		Out = FDisplayXRHandSample();
		return;
	}
	const int32 ReadIdx = HandsReadIndex.Load();
	Out = HandsBuffer[ReadIdx].Hands[HandIndex];
}

FDisplayXRRigRaw FDisplayXRSession::GetRigRaw() const
{
	const int32 ReadIdx = RigRawReadIndex.Load();
	return RigRawBuffer[ReadIdx];
}
