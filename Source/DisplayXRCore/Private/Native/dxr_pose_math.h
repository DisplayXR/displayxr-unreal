// Copyright 2026, DisplayXR contributors
// SPDX-License-Identifier: Apache-2.0
//
// Plain-C++ pose math shared by the plugin and the standalone test under
// Scripts/tests/. Deliberately UE-free (no FVector / FQuat) so it can be
// compiled and checked with a bare clang/gcc on any box, including one with
// no Unreal install. DisplayXRStereoMath.h wraps these into UE types.
//
// Conventions:
//  - OpenXR: metres, right-handed, +X right, +Y up, -Z forward (+Z toward the
//    viewer in display space). Quaternions are (x, y, z, w), Hamilton product,
//    rotating a vector as q * v * conj(q).
//  - UE: centimetres, left-handed, +X forward, +Y right, +Z up. Same
//    quaternion storage and product convention (FQuat::RotateVector is
//    q * v * conj(q)).
//
// The OpenXR -> UE basis change is a reflection (det = -1), so a rotation by
// angle t about axis a maps to a rotation by -t about the remapped axis: the
// mapped quaternion is (map(axis), -w), which is what Epic's OpenXRCore
// ToFQuat does: (-z, x, y, -w). Dropping the sign on w yields the conjugate,
// i.e. the rotation the wrong way round. Scripts/tests/pose_math_test.cpp
// pins this.

#pragma once

#include <openxr/openxr.h>

#include <cmath>

namespace dxr_pose
{

inline XrQuaternionf QuatMul(const XrQuaternionf& a, const XrQuaternionf& b)
{
	XrQuaternionf r;
	r.w = a.w * b.w - a.x * b.x - a.y * b.y - a.z * b.z;
	r.x = a.w * b.x + a.x * b.w + a.y * b.z - a.z * b.y;
	r.y = a.w * b.y - a.x * b.z + a.y * b.w + a.z * b.x;
	r.z = a.w * b.z + a.x * b.y - a.y * b.x + a.z * b.w;
	return r;
}

inline XrQuaternionf QuatConj(const XrQuaternionf& q)
{
	return XrQuaternionf{-q.x, -q.y, -q.z, q.w};
}

/** q * v * conj(q). */
inline XrVector3f QuatRotate(const XrQuaternionf& q, const XrVector3f& v)
{
	const XrQuaternionf p{v.x, v.y, v.z, 0.0f};
	const XrQuaternionf r = QuatMul(QuatMul(q, p), QuatConj(q));
	return XrVector3f{r.x, r.y, r.z};
}

/** a o b: apply b first, then a (a.pos + a.rot(b.pos), a.q * b.q). */
inline XrPosef PoseMul(const XrPosef& a, const XrPosef& b)
{
	XrPosef r;
	r.orientation = QuatMul(a.orientation, b.orientation);
	const XrVector3f t = QuatRotate(a.orientation, b.position);
	r.position = XrVector3f{a.position.x + t.x, a.position.y + t.y, a.position.z + t.z};
	return r;
}

inline XrPosef PoseInverse(const XrPosef& p)
{
	XrPosef r;
	r.orientation = QuatConj(p.orientation);
	const XrVector3f t = QuatRotate(r.orientation, p.position);
	r.position = XrVector3f{-t.x, -t.y, -t.z};
	return r;
}

inline XrPosef PoseIdentity()
{
	return XrPosef{{0.0f, 0.0f, 0.0f, 1.0f}, {0.0f, 0.0f, 0.0f}};
}

/** Rebase a pose given in a base space into the frame of `frame` (also given in
 *  that base space): inv(frame) o pose. This is how a LOCAL-space hand joint
 *  becomes display-plane-relative given XrViewDisplayRawDXR::displayPlanePose. */
inline XrPosef PoseInFrame(const XrPosef& frame, const XrPosef& pose)
{
	return PoseMul(PoseInverse(frame), pose);
}

// ---------------------------------------------------------------------------
// Hand joints and the view rig.
// ---------------------------------------------------------------------------

/** The XR_DXR_view_rig spec version that accepts the rig descriptor on
 *  XrHandJointsLocateInfoEXT::next and returns the joints in the RIG frame,
 *  i.e. the transform the views get (runtime #2189, released in v2.47.1).
 *  An older runtime ignores the chained rig and returns base-space joints
 *  with no error, so this is gated on the advertised extensionVersion, not on
 *  the extension name (the runtime spec says so explicitly). The name-only
 *  rule for the views does not apply here: that rule exists because runtime
 *  v2.0.0 advertised 1 while carrying the spec-3 structs, and nothing below 4
 *  carries rig-scoped joints. */
constexpr uint32_t ViewRigHandJointsSpecVersion = 4;

inline bool RuntimeLocatesRigScopedHandJoints(uint32_t viewRigExtensionVersion)
{
	return viewRigExtensionVersion >= ViewRigHandJointsSpecVersion;
}

/** What the plugin still applies to a located joint (in metres, OpenXR axes)
 *  before the OpenXR -> UE conversion: p_rig = scale * (p + (0, 0, offsetZ)). */
/**
 * XrCameraRigDXR::metersToVirtual for the camera rig (XR_DXR_view_rig section 3).
 *
 * The camera rig's gain is f = metersToVirtual * convergenceDiopters * N (N =
 * nominal viewer distance, metres); head-motion parallax and disparity are both
 * multiplied by f, and f = 1 is angle-true. With metersToVirtual fixed at 1, f
 * falls as 1/convergence and depth fades as the convergence plane moves away
 * (DisplayXR/displayxr-unreal#90).
 *
 *  - scaleDepthWithConvergence false: 1 (metres stay metres; the old behaviour).
 *  - true: 1 / (convergenceDiopters * N), so f = 1 at any convergence. Infinite
 *    convergence (0 diopters) or an unknown N has no such scale: 1.
 *
 * Deliberately NOT the framing scale 2 tan(vFov/2) / (convergenceDiopters *
 * canvasHeight): the spec warns that it gives f = tan(vFov/2) / tan(canvas
 * vFov/2), several times too much depth for a wide camera on a small canvas.
 */
inline float CameraRigMetersToVirtual(bool scaleDepthWithConvergence, float convergenceDiopters, float nominalZ)
{
	if (!scaleDepthWithConvergence || !(convergenceDiopters > 1.0e-4f) || !(nominalZ > 0.0f))
	{
		return 1.0f;
	}
	return 1.0f / (convergenceDiopters * nominalZ);
}

struct HandRigMapping
{
	float scale;
	float offsetZ;
};

/**
 * The plugin-side mapping for a located hand joint.
 *
 *  - jointsInRigFrame: the runtime already applied the rig (spec 4). Nothing
 *    is left to do: identity. This is the only path that is right for a
 *    canvas that is not centred on the display (a window, an editor
 *    viewport): the rig frame is centred on the CANVAS, which the runtime
 *    resolved and the plugin does not know.
 *  - otherwise (runtime older than spec 4): the joint is display-plane
 *    relative and the plugin re-derives the eyes' mapping. Display rig:
 *    m2v = vdh / canvasHeight. Camera rig: the nominal-viewer shift, then x the
 *    metersToVirtual the session submits (CameraRigMetersToVirtual; 1 unless
 *    UDisplayXRCamera::bScaleDepthWithConvergence is on), as the runtime scales
 *    the eye. Correct only for a canvas centred on the display.
 */
inline HandRigMapping HandRigMappingFor(bool jointsInRigFrame, bool cameraCentric, float virtualDisplayHeight,
                                        float canvasHeight, float nominalZ, float cameraMetersToVirtual = 1.0f)
{
	if (jointsInRigFrame)
	{
		return HandRigMapping{1.0f, 0.0f};
	}
	if (cameraCentric)
	{
		return HandRigMapping{cameraMetersToVirtual > 0.0f ? cameraMetersToVirtual : 1.0f, -nominalZ};
	}
	return HandRigMapping{canvasHeight > 0.0f ? virtualDisplayHeight / canvasHeight : 1.0f, 0.0f};
}

// ---------------------------------------------------------------------------
// Controller / stylus action-space poses and the view rig.
// ---------------------------------------------------------------------------

/**
 * Mapping from an action-space pose located in the view locate's space
 * (LOCAL) into the rig frame the views are in.
 *
 * The runtime places a display-relative (RIG_LOCAL) controller on the plane
 * the session's chained rig puts the physical display at, but UNSCALED: the
 * pose is `plane o (s L)` in metres, with `s L` the canvas point (runtime spec
 * input-provider-discovery.md section 4b.4, XR_DXR_view_rig section 2). The
 * views, and spec-4/5 rig-scoped hand joints, are in the rig frame, where that
 * same canvas point is scaled by the rig's gain about the plane. So a pen
 * touching the glass lands on the zero-parallax plane, and a pen 1 cm in front
 * of it lands `gain` cm in front, exactly where its rendered tip appears:
 *
 *     p_rig = plane o (scale * (inv(plane) o p_located))
 *
 * Orientation is unchanged (the scale is uniform about the plane).
 *
 * Opt-in only (CVar DisplayXR.Controllers.RigMapping 1). A runtime that
 * registers a stylus to the glass (an XRT_TRACKING_TYPE_RIG_LOCAL_PHYSICAL
 * origin, input-provider-discovery.md section 4b.4a) already returns its
 * action spaces in the rig frame, glass scale included; applying this on top
 * would scale the pen twice. By default the plug-in uses located poses as-is.
 */
struct ControllerRigMapping
{
	XrPosef plane; //!< the rig's image of the physical display plane, in the locate space
	float scale;   //!< rig units per located metre about that plane
};

/** No rig chained (or the mapping disabled): located poses are used as-is. */
inline ControllerRigMapping ControllerRigMappingIdentity()
{
	return ControllerRigMapping{PoseIdentity(), 1.0f};
}

/**
 * Display rig: the plane is the rig pose (the rig frame is canvas-centred, so
 * the canvas centre maps to `pose`), the gain is the one the hand joints get:
 * perspectiveFactor * virtualDisplayHeight / canvasHeight.
 */
inline ControllerRigMapping ControllerRigMappingForDisplayRig(const XrPosef& rigPose, float perspectiveFactor,
                                                              float virtualDisplayHeight, float canvasHeight)
{
	const float pf = perspectiveFactor > 0.0f ? perspectiveFactor : 1.0f;
	const float scale =
	    (canvasHeight > 0.0f && virtualDisplayHeight > 0.0f) ? pf * virtualDisplayHeight / canvasHeight : 1.0f;
	return ControllerRigMapping{rigPose, scale};
}

/**
 * Camera rig (XR_DXR_view_rig spec 5): the physical glass sits on the
 * convergence plane, `1 / convergenceDiopters` in front of the camera (-Z),
 * and the gain is the camera's virtual screen height at that plane over the
 * canvas height: V = 2 tan(verticalFov / 2) / convergenceDiopters. At infinite
 * convergence (0 diopters) there is no glass plane and the poses stay metric
 * about the rig pose.
 */
inline ControllerRigMapping ControllerRigMappingForCameraRig(const XrPosef& rigPose, float convergenceDiopters,
                                                             float verticalFov, float canvasHeight)
{
	if (convergenceDiopters <= 0.0f || verticalFov <= 0.0f || canvasHeight <= 0.0f)
	{
		return ControllerRigMapping{rigPose, 1.0f};
	}
	const XrPosef glassInRig{{0.0f, 0.0f, 0.0f, 1.0f}, {0.0f, 0.0f, -1.0f / convergenceDiopters}};
	const float v = 2.0f * static_cast<float>(std::tan(verticalFov * 0.5f)) / convergenceDiopters;
	return ControllerRigMapping{PoseMul(rigPose, glassInRig), v / canvasHeight};
}

/** Apply a ControllerRigMapping to a located pose. */
inline XrPosef MapControllerPoseToRig(const ControllerRigMapping& m, const XrPosef& located)
{
	XrPosef rel = PoseInFrame(m.plane, located);
	rel.position = XrVector3f{rel.position.x * m.scale, rel.position.y * m.scale, rel.position.z * m.scale};
	return PoseMul(m.plane, rel);
}

// ---------------------------------------------------------------------------
// OpenXR <-> UE axis / unit conversion on raw floats. `scale` is the
// metres -> UE-units factor (100 for the engine default WorldToMeters).
// ---------------------------------------------------------------------------

struct Vec3 { double x, y, z; };
struct Quat { double x, y, z, w; };

/** OpenXR (m, X right / Y up / Z toward viewer) -> UE (cm, X forward / Y right / Z up). */
inline Vec3 OpenXRPositionToUE(const XrVector3f& v, double scale)
{
	return Vec3{-v.z * scale, v.x * scale, v.y * scale};
}

/** Matches Epic's OpenXRCore ToFQuat: (-z, x, y, -w). */
inline Quat OpenXROrientationToUE(const XrQuaternionf& q)
{
	return Quat{-q.z, q.x, q.y, -q.w};
}

inline XrVector3f UEPositionToOpenXR(const Vec3& v, double scale)
{
	return XrVector3f{
		static_cast<float>(v.y / scale),
		static_cast<float>(v.z / scale),
		static_cast<float>(-v.x / scale)};
}

/** Matches Epic's OpenXRCore ToXrQuat: (Y, Z, -X, -W). */
inline XrQuaternionf UEOrientationToOpenXR(const Quat& q)
{
	return XrQuaternionf{
		static_cast<float>(q.y),
		static_cast<float>(q.z),
		static_cast<float>(-q.x),
		static_cast<float>(-q.w)};
}

} // namespace dxr_pose
