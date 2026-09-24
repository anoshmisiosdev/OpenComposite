#pragma once

#include "generated/interfaces/vrtypes.h"
#include <array>
#include <mutex>
#include <openxr/openxr.h>
#include <shared_mutex>
#include <unordered_map>
// Note: Xru stands for openXR Utilities

/**
 * Unfortunately OpenXR doesn't define it's own eye constants, but since we know the order
 * for stereoscopic displays (only one of OpenXR's targets, hence why there's no enum for it) we
 * can just define our own.
 *
 * See OpenXR spec section 8.1
 * https://www.khronos.org/registry/OpenXR/specs/1.0/html/xrspec.html#view_configuration_type
 */
enum XruEye : int {
	XruEyeLeft = 0,
	XruEyeRight = 1,
	XruEyeCount = 2,
};

struct XruCachedViews {
	XrViewState viewState{};
	uint32_t viewCount{};
	std::array<XrView, XruEyeCount> views{};
};

// A macro to ifndef against for a section being ported, so we can remove it to make sure we
// haven't missed anything
#define OC_XR_PORT

#define XR_STUBBED() \
	OOVR_ABORTF("Hit not-yet-ported-to-OpenXR stubbed function at %s:%d func %s", __FILE__, __LINE__, __func__);

#define LINUX_STUBBED() \
	OOVR_ABORTF("Hit not-yet-ported-to-Linux stubbed function at %s:%d func %s", __FILE__, __LINE__, __func__);

// Useful maths typ
// NOTE: THESE ARE DEPRECATED, REMOVE, AND USE THE GLM NAMES
#include <glm/gtc/type_ptr.hpp>
#include <glm/mat4x4.hpp>
#include <glm/vec3.hpp>
typedef glm::mat4 MfMatrix4f;
typedef glm::vec3 MfVector3f;

class XrSessionGlobals {
public:
	XrSessionGlobals();

	XrSpace floorSpace;
	XrSpace seatedSpace;
	XrSpace viewSpace;

	XrSystemProperties systemProperties = { XR_TYPE_SYSTEM_PROPERTIES };
	XrSystemHandTrackingPropertiesEXT handTrackingProperties = { XR_TYPE_SYSTEM_HAND_TRACKING_PROPERTIES_EXT };

	// Set by XrBackend
	XrTime nextPredictedFrameTime = 1;

	/**
	 * The latest time we've observed from the runtime. This will be set before a frame is submitted, so for
	 * stuff that needs a time (but it probably doesn't matter much) this can be used.
	 *
	 * For stuff where the next frame time is ideal but some valid time is required, see GetBestTime().
	 *
	 * Note that due to poor implementation, this may lag a long way before nextPredictedFrameTime.
	 *
	 * Zero or negative values for XrTime will result in XR_ERROR_TIME_INVALID so initialise to 1.
	 */
	XrTime latestTime = 1;

	/**
	 * Returns nextPredictedFrameTime if available, otherwise returns latestTime.
	 */
	XrTime GetBestTime();

	/**
	 * Returns a XruCachedViews containing the cached result of a xrLocateViews call with the specified space.
	 */
	XruCachedViews GetCachedViews(XrSpace space);

	/**
	 * Discard all cached xrLocateViews results. This invalidates the references returned by GetCachedViews.
	 */
	void ClearCachedViews();

private:
	/**
	 * Makes sure calls involving the cached views map are guarded, since maps are not thread-safe.
	 */
	std::mutex cachedViewsMtx{};

	std::unordered_map<XrSpace, XruCachedViews> cachedViews{};
};

/**
 * The per-eye view the app was last told about: the FOV it got from GetProjectionRaw/GetProjectionMatrix
 * and the eye pose it got from GetEyeToHeadTransform, plus the runtime's current per-eye FOV.
 *
 * Many games (HITMAN 3) query the projection once at startup and cache it, while the runtime's views can
 * change afterwards: OXRSys reports a placeholder symmetric FOV and 63mm IPD until a headset client streams
 * its real (asymmetric) values. An image rendered for the old FOV and displayed with the new one is shifted
 * outwards in each eye (about 10.75 degrees per eye on a Quest 2), which can't be fused. Compositors that can
 * resample (DX12Compositor) remap the image from the app's FOV to the runtime's; otherwise the frame is
 * submitted with the app's FOV, which is correct for runtimes that honour the layer's fov.
 */
struct XrAppViewState {
	std::mutex mutex;
	bool fovValid[2] = {};
	XrFovf fov[2] = {};
	bool eyePoseValid[2] = {};
	XrPosef eyePose[2] = {}; // eye relative to the head (view space)
	bool runtimeFovValid[2] = {};
	XrFovf runtimeFov[2] = {}; // what the runtime reported for the frame being rendered
};
extern XrAppViewState xr_app_views;

static inline bool xr_fov_equal(const XrFovf& a, const XrFovf& b)
{
	auto eq = [](float x, float y) { return x - y < 1e-4f && y - x < 1e-4f; };
	return eq(a.angleLeft, b.angleLeft) && eq(a.angleRight, b.angleRight) && eq(a.angleUp, b.angleUp) && eq(a.angleDown, b.angleDown);
}

class SessionLock;
// A wrapper around the XrSession to prevent session destruction while it's being accessed
class SessionWrapper {

	std::shared_mutex mutex;
	XrSession session = XR_NULL_HANDLE;
	friend SessionLock;

public:
	/*
	 * Gets a reference to the underlying XrSession that won't be changed while in use.
	 */
	XrSession& get();

	/*
	 * Provides a RAII-style lock on accesses to the XrSession. Prevents any other thread from obtaining get() or lock_shared().
	 */
	SessionLock lock();

	/*
	 * Provides a RAII-style lock on modification to the XrSession. Prevents any other thread from obtaining lock().
	 */
	[[nodiscard]] SessionLock lock_shared();

	/*
	 * Resets the underlying XrSession to XR_NULL_HANDLE. Does not actually call xrDestroySession.
	 */
	void reset();
};

// This class is to prevent having to litter mutexes everywhere.
// It gets a shared_lock or lock on the session mutex and the mutex gets unlocked (on destruction)
// after whatever function call needs the session completes.
class SessionLock {
	std::shared_lock<std::shared_mutex> shared_lock;
	std::unique_lock<std::shared_mutex> lock;
	SessionWrapper& parent;
	bool owner = false;
	inline static thread_local bool thread_owns_lock = false;

public:
	SessionLock(SessionWrapper& p, bool exclusive);
	~SessionLock();
	operator XrSession&();
};

XrSpace xr_space_from_tracking_origin(vr::ETrackingUniverseOrigin origin);
XrSpace xr_space_from_ref_space_type(XrReferenceSpaceType spaceType);

XrQuaternionf yRotation(XrQuaternionf& q, XrQuaternionf& r);
void rotate_vector_by_quaternion(const XrVector3f& v, const XrQuaternionf& q, XrVector3f& vprime);

extern XrInstance xr_instance;
extern SessionWrapper xr_session;
extern XrSystemId xr_system;
XrViewConfigurationView& xr_main_view(XruEye view_id);
extern XrSessionGlobals* xr_gbl;

/*
 * xr_gbl is deleted and recreated by DrvOpenXR::SetupSession (e.g. on a
 * graphics-binding rebuild once a game submits its own D3D11 device - the
 * SteamVR-plugin behaviour UE4 titles trigger during startup), and it is
 * briefly null while that happens. Any code that reads xr_gbl outside of
 * SetupSession itself (which only touches it after finishing the
 * recreation) needs to guard against that window - see the spin-wait
 * pattern this mirrors in DrvOpenXR/XrHMD.cpp (GetEyeToHeadTransform,
 * GetPose, GetProjectionMatrix, GetProjectionRaw, GetIPD), which is where
 * this exact race was first reproduced and fixed with a controlled test
 * (test/openvr_d3d11_test.cpp). Call this before the first xr_gbl-> access
 * in any function reachable from a thread other than the one running
 * SetupSession (tracking/pose queries, input polling, render model
 * component lookups, etc. all qualify).
 */
void WaitForXrGbl();

class XrExt;
extern XrExt* xr_ext;
