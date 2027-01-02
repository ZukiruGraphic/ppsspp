// Copyright (c) 2012- PPSSPP Project.
//
// This program is free software: you can redistribute it and/or modify
// it under the terms of the GNU General Public License as published by
// the Free Software Foundation, version 2.0 or later versions.

#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <cstring>
#include <deque>
#include <mutex>
#include <unordered_map>

#include "Common/Log.h"
#include "Common/TimeUtil.h"
#include "Core/MemMap.h"
#include "GPU/ge_constants.h"
#include "GPU/GPUState.h"
#include "GPU/GPUStateSIMDUtil.h"
#include "GPU/Common/AdvanceCapture.h"
#include "GPU/Common/TextureCacheCommon.h"
#include "GPU/Common/TextureDecoder.h"
#include "GPU/Common/VertexDecoderCommon.h"
#include "GPU/Common/VertexReader.h"

static std::atomic<bool> g_advanceCaptureEnabled{false};
static std::atomic<uint32_t> g_advanceNeeds{ADVANCE_NEED_ALL};
// Presentation-depth mode near/far tracking (see AdvanceCapture.h).
static std::atomic<bool> g_advanceDepthTracking{false};
static std::atomic<float> g_trackedNearRecording{0.0f};
static std::atomic<float> g_trackedFarRecording{0.0f};
static std::atomic<float> g_trackedNearPresented{0.0f};
static std::atomic<float> g_trackedFarPresented{0.0f};
static AdvanceLightState g_lightRecording;
static AdvanceLightState g_lightPresented;
static bool g_lightRecordingValid = false;
// Recording accumulates GE draws until the display flip that shows
// the frame they produced; presented is that snapshot. Clearing the
// recording per host frame (vblank) split a 30fps game's frame into
// two half-geometry captures presented against the previous color
// frame, which flickered/swam in motion and alternated with the
// phase 2a fallback on duplicate presents.
static AdvanceCaptureFrame g_recordingFrame;
static AdvanceCaptureFrame g_presentedFrame;
static uint64_t g_flipCounter = 0;
static std::atomic<uint64_t> g_presentedFrameId{0};
// Guards g_presentedFrame (flip swap on CPU thread vs snapshot copy on
// render thread) and, in AdvanceCaptureSetEnabled, the recording clear
// against a record in progress. Recording itself is CPU-thread only.
static std::mutex g_presentedMutex;

static void ClearCaptureFrame(AdvanceCaptureFrame &frame) {
	// Clear in place: assigning a fresh frame freed the vertex vectors
	// every frame, so capture paid realloc+copy growth from zero on
	// every single frame.
	frame.verts.clear();
	frame.vertsCompact.clear();
	frame.draws.clear();
	frame.uiVerts.clear();
	frame.uiDraws.clear();
	frame.uiRecordedDraws = 0;
	frame.alphaTextures.clear();
	frame.nearZ = 0.0f;
	frame.farZ = 0.0f;
	frame.depthAutoNear = 0.0f;
	frame.depthAutoFar = 1.0f;
	memset(frame.depthHist, 0, sizeof(frame.depthHist));
	frame.culledTris = 0;
	frame.extendedPrims = 0;
	frame.recordedDraws = 0;
	frame.skippedDraws = 0;
	frame.skippedThroughOrClear = 0;
	frame.skippedNoDepth = 0;
	frame.skippedBlended = 0;
	frame.skippedColorMask = 0;
	frame.behindTris = 0;
	frame.insideVerts = 0;
	frame.noNormalVerts = 0;
	frame.faceNormalTris = 0;
	frame.alphaDraws = 0;
	frame.alphaSkipped = 0;
	frame.alphaCacheHits = 0;
	frame.alphaCacheMisses = 0;
	frame.captureTicks = 0;
	frame.cameraHack = false;
	frame.overflowed = false;
}

// Expanded triangle vertices per frame. A busy PSP scene is well under
// this; the cap only guards against pathological accumulation when
// presentation doesn't run for several frames.
// 262k verts * 72 bytes = ~19MB replay buffer (40 bytes/vert in the
// compact depth/normal-only layout). The Vulkan thin3d Draw
// copies the whole bound buffer into the push pool on every draw call,
// so replay cost scales with buffer size; keep this modest.
// 320k: truncation drops whole draws, and which draws survive
// varies as the camera moves, so overflow pops geometry in motion.
// The throttled log reports overflow=1 if this still binds.
static constexpr size_t MAX_CAPTURE_VERTS = 327680;

void AdvanceCaptureSetEnabled(bool enabled, uint32_t needs) {
	needs = needs ? needs : (uint32_t)ADVANCE_NEED_ALL;
	const bool wasEnabled = g_advanceCaptureEnabled.load();
	const uint32_t oldNeeds = g_advanceNeeds.load();
	if (enabled != wasEnabled) {
		INFO_LOG(Log::FrameBuf, "AdvanceCapture %s", enabled ? "enabled" : "disabled");
	}
	// Publish the flag first so a record in progress on the CPU thread
	// stops at the next prim, then clear under the lock that also
	// serializes AdvanceCaptureRecordPrim.
	g_advanceCaptureEnabled = enabled;
	g_advanceNeeds = needs;
	std::lock_guard<std::mutex> guard(g_presentedMutex);
	if (enabled && (!wasEnabled || needs != oldNeeds)) {
		// Fresh recording: a partial frame, or verts in the other
		// layout (compact vs full), would corrupt the snapshot.
		ClearCaptureFrame(g_recordingFrame);
	}
	if (!enabled) {
		// Release the big buffers; the alpha mask cache is kept so
		// re-enabling a test shader doesn't re-decode every texture.
		g_recordingFrame = AdvanceCaptureFrame();
		g_presentedFrame = AdvanceCaptureFrame();
		g_presentedFrameId = 0;
	}
}

bool AdvanceCaptureEnabled() {
	return g_advanceCaptureEnabled.load();
}

uint32_t AdvanceCaptureNeeds() {
	return g_advanceNeeds.load();
}

void AdvanceCaptureBeginFrame() {
	// Host-frame boundary only; the recording keeps accumulating
	// until the flip that displays the frame being rendered. See
	// g_recordingFrame above.
}

void AdvanceCaptureFlip() {
	if (g_advanceDepthTracking.load() && g_trackedNearRecording.load() > 0.0f) {
		g_trackedNearPresented = g_trackedNearRecording.load();
		g_trackedFarPresented = g_trackedFarRecording.load();
		std::lock_guard<std::mutex> guard(g_presentedMutex);
		if (g_lightRecordingValid) {
			// Log only when the presented state actually changes
			// (scene/area change), not per frame.
			bool changed = g_lightPresented.lightState[3] < 0.5f;
			for (int i = 0; i < 4 && !changed; i++) {
				changed = g_lightRecording.lightColor[i][3] != g_lightPresented.lightColor[i][3] ||
					std::fabs(g_lightRecording.lightDir[i][0] - g_lightPresented.lightDir[i][0]) > 0.01f ||
					std::fabs(g_lightRecording.lightDir[i][1] - g_lightPresented.lightDir[i][1]) > 0.01f ||
					std::fabs(g_lightRecording.lightDir[i][2] - g_lightPresented.lightDir[i][2]) > 0.01f;
			}
			g_lightPresented = g_lightRecording;
		g_lightRecordingValid = false;
			if (changed) {
				const AdvanceLightState &s = g_lightPresented;
				NOTICE_LOG(Log::FrameBuf, "Advance lights: lighting=%.0f matupdate=%.0f vcolor=%.0f ambient=(%.2f,%.2f,%.2f) matdiff=(%.2f,%.2f,%.2f) cam=(%.1f,%.1f,%.1f)",
					s.cameraPos[3], s.lightState[0], s.lightState[2],
					s.ambientColor[0], s.ambientColor[1], s.ambientColor[2],
					s.materialDiffuse[0], s.materialDiffuse[1], s.materialDiffuse[2],
					s.cameraPos[0], s.cameraPos[1], s.cameraPos[2]);
				for (int i = 0; i < 4; i++) {
					NOTICE_LOG(Log::FrameBuf, "Advance light%d: enabled=%.0f type=%.0f comp=%.0f pos=(%.2f,%.2f,%.2f) dir=(%.3f,%.3f,%.3f) diffuse=(%.2f,%.2f,%.2f) ambient=(%.2f,%.2f,%.2f) specular=(%.2f,%.2f,%.2f)",
						i, s.lightColor[i][3], s.lightPos[i][3], s.lightDir[i][3],
						s.lightPos[i][0], s.lightPos[i][1], s.lightPos[i][2],
						s.lightDir[i][0], s.lightDir[i][1], s.lightDir[i][2],
						s.lightColor[i][0], s.lightColor[i][1], s.lightColor[i][2],
						s.lightAmbient[i][0], s.lightAmbient[i][1], s.lightAmbient[i][2],
						s.lightSpecular[i][0], s.lightSpecular[i][1], s.lightSpecular[i][2]);
				}
			}
		}
	}
	g_trackedNearRecording = 0.0f;
	g_trackedFarRecording = 0.0f;
	if (!g_advanceCaptureEnabled.load()) {
		return;
	}
	std::lock_guard<std::mutex> guard(g_presentedMutex);
	// Hold the last good snapshot over an empty recording. With
	// frameskip the skipped GE frame records nothing (its prims never
	// reach SubmitPrim), and a flip landing on it would present an
	// all-clear purple normal buffer alternating with the full one.
	// The displayed color frame is still the previous one then, so
	// its normal buffer is the correct one to keep showing.
	if ((g_recordingFrame.empty() || g_recordingFrame.insideVerts == 0) &&
			!g_presentedFrame.empty() && g_presentedFrame.insideVerts > 0) {
		ClearCaptureFrame(g_recordingFrame);
		return;
	}
	// Auto depth range from the recording's linear-depth histogram:
	// 2nd..98th percentile of inside verts, widened to at least 0.05,
	// then smoothed against the previous presented range so the
	// depth view doesn't pump as geometry enters/leaves.
	{
		uint64_t total = 0;
		for (uint32_t c : g_recordingFrame.depthHist) {
			total += c;
		}
		if (total > 100) {
			auto percentile = [&](double q) {
				const uint64_t target = (uint64_t)(total * q);
				uint64_t acc = 0;
				for (int i = 0; i < 64; i++) {
					acc += g_recordingFrame.depthHist[i];
					if (acc > target) {
						return (i + 0.5f) / 64.0f;
					}
				}
				return 1.0f;
			};
			float lo = percentile(0.02);
			float hi = percentile(0.98);
			if (hi - lo < 0.05f) {
				const float mid = (lo + hi) * 0.5f;
				lo = std::max(0.0f, mid - 0.025f);
				hi = std::min(1.0f, mid + 0.025f);
			}
			if (g_presentedFrame.depthAutoFar > g_presentedFrame.depthAutoNear &&
					g_presentedFrame.frameId != 0) {
				lo = g_presentedFrame.depthAutoNear * 0.8f + lo * 0.2f;
				hi = g_presentedFrame.depthAutoFar * 0.8f + hi * 0.2f;
			}
			g_recordingFrame.depthAutoNear = lo;
			g_recordingFrame.depthAutoFar = hi;
		}
	}
	// Swap capacities along with contents so neither side reallocs.
	// Under g_presentedMutex: the render thread copies the snapshot
	// out under the same lock (AdvanceCaptureSnapshot), so it can
	// never observe the swap/clear/recording overwrite mid-replay.
	std::swap(g_recordingFrame, g_presentedFrame);
	ClearCaptureFrame(g_recordingFrame);
	g_presentedFrame.frameId = ++g_flipCounter;
	g_presentedFrameId = g_presentedFrame.frameId;
}

AdvanceCaptureFrame AdvanceCaptureSnapshot() {
	std::lock_guard<std::mutex> guard(g_presentedMutex);
	return g_presentedFrame;
}

uint64_t AdvanceCapturePresentedFrameId() {
	return g_presentedFrameId.load();
}

void AdvanceCapturePresentedDepthParams(float *nearZ, float *farZ, float *autoNear, float *autoFar) {
	std::lock_guard<std::mutex> guard(g_presentedMutex);
	*nearZ = g_presentedFrame.nearZ;
	*farZ = g_presentedFrame.farZ;
	*autoNear = g_presentedFrame.depthAutoNear;
	*autoFar = g_presentedFrame.depthAutoFar;
}

void AdvanceCaptureFrame::DominantTarget(uint32_t *addr, int *rtWidth, int *rtHeight) const {
	// Few distinct targets per frame; a small linear tally is fine.
	// Keyed by address AND size (see header).
	struct Target { uint32_t addr; int w; int h; uint32_t count; };
	Target targets[16] = {};
	int numTargets = 0;
	for (const auto &draw : draws) {
		int i = 0;
		for (; i < numTargets; i++) {
			if (targets[i].addr == draw.framebufAddr && targets[i].w == draw.rtWidth && targets[i].h == draw.rtHeight) {
				break;
			}
		}
		if (i == numTargets) {
			if (numTargets >= 16) {
				continue;
			}
			targets[numTargets++] = {draw.framebufAddr, draw.rtWidth, draw.rtHeight, 0};
		}
		targets[i].count += draw.count;
	}
	*addr = 0;
	*rtWidth = 0;
	*rtHeight = 0;
	uint32_t bestCount = 0;
	for (int i = 0; i < numTargets; i++) {
		if (targets[i].count > bestCount) {
			bestCount = targets[i].count;
			*addr = targets[i].addr;
			*rtWidth = targets[i].w;
			*rtHeight = targets[i].h;
		}
	}
}

uint32_t AdvanceCaptureFrame::DominantFramebufAddr() const {
	uint32_t addr;
	int w, h;
	DominantTarget(&addr, &w, &h);
	return addr;
}

bool AdvanceCaptureFrame::HasNormals(uint32_t framebufAddr) const {
	for (const auto &draw : draws) {
		if (draw.framebufAddr == framebufAddr && draw.hasNormal) {
			return true;
		}
	}
	return false;
}

// GE 4x3 matrices are column-major with 3-float columns (see Math3D.h
// Vec3ByMatrix43). w is 1 for positions, 0 for normals.
static void Transform43(float out[3], const float v[3], const float m[12], float w) {
	out[0] = v[0] * m[0] + v[1] * m[3] + v[2] * m[6] + w * m[9];
	out[1] = v[0] * m[1] + v[1] * m[4] + v[2] * m[7] + w * m[10];
	out[2] = v[0] * m[2] + v[1] * m[5] + v[2] * m[8] + w * m[11];
}

static float Clamp01(float v) {
	return std::max(0.0f, std::min(1.0f, v));
}

// Derive near/far from a standard perspective projection. With
// clipZ = a*viewZ + b and w = -viewZ (camera looking down -Z), the near
// plane (clipZ/w = -1 at distance near) and far plane (clipZ/w = 1)
// give near = b/(a-1), far = b/(a+1). Returns false for projections
// that don't fit (orthographic, mirrored, degenerate).
// PSP games commonly use an infinite far plane (a == -1 exactly, e.g.
// Monster Hunter proj[10] = -1, proj[14] = -60, near = 30): far is then
// reported as near * 256, the range the log depth encoding covers.
static bool ProjNearFar(const float proj[16], float *nearZ, float *farZ) {
	const float a = proj[10];
	const float b = proj[14];
	const float c = proj[11];
	if (std::fabs(c + 1.0f) > 0.01f || std::fabs(a - 1.0f) < 0.0001f) {
		return false;
	}
	const float n = b / (a - 1.0f);
	if (!(n > 0.0f) || !std::isfinite(n)) {
		return false;
	}
	float f;
	if (std::fabs(a + 1.0f) < 0.0001f) {
		f = n * 256.0f;
	} else {
		f = b / (a + 1.0f);
		if (!(f > n) || !std::isfinite(f)) {
			return false;
		}
		// Cap the encoding range at near * 256 so log depth keeps
		// useful precision in an RGBA8 texture.
		f = std::min(f, n * 256.0f);
	}
	*nearZ = n;
	*farZ = f;
	return true;
}

void AdvanceSetDepthTracking(bool enabled) {
	g_advanceDepthTracking = enabled;
	if (!enabled) {
		g_trackedNearRecording = 0.0f;
		g_trackedFarRecording = 0.0f;
		g_trackedNearPresented = 0.0f;
		g_trackedFarPresented = 0.0f;
		std::lock_guard<std::mutex> guard(g_presentedMutex);
		g_lightRecording = AdvanceLightState();
		g_lightPresented = AdvanceLightState();
		g_lightRecordingValid = false;
	}
}

static void Color24ToFloat4(float out[4], uint32_t rgb, float a) {
	out[0] = (rgb & 0xFF) / 255.0f;
	out[1] = ((rgb >> 8) & 0xFF) / 255.0f;
	out[2] = ((rgb >> 16) & 0xFF) / 255.0f;
	out[3] = a;
}

static void Normalize3(float v[3]) {
	const float len = std::sqrt(v[0] * v[0] + v[1] * v[1] + v[2] * v[2]);
	if (len > 0.0001f) {
		v[0] /= len; v[1] /= len; v[2] /= len;
	} else {
		v[0] = 0.0f; v[1] = 0.0f; v[2] = 1.0f;
	}
}

// Snapshot the GE light/material registers exactly as the color
// pass consumes them (ShaderUniforms LightUpdateUniforms). Called
// from AdvanceNoteDepthPrim on the first eligible 3D prim of the
// frame; games set scene lights before the world draws, so this
// is the sun/ambient setup for the whole frame in practice.
static void SnapshotLightState(bool hasVertexColor) {
	AdvanceLightState s;
	for (int i = 0; i < 4; i++) {
		const bool enabled = gstate.isLightingEnabled() && gstate.isLightChanEnabled(i);
		const int type = (int)gstate.getLightType(i);
		float pos[3] = { getFloat24(gstate.lpos[i * 3]), getFloat24(gstate.lpos[i * 3 + 1]), getFloat24(gstate.lpos[i * 3 + 2]) };
		float dir[3] = { getFloat24(gstate.ldir[i * 3]), getFloat24(gstate.ldir[i * 3 + 1]), getFloat24(gstate.ldir[i * 3 + 2]) };
		if (type == GE_LIGHTTYPE_DIRECTIONAL) {
			Normalize3(pos);  // directional lpos is the to-light direction
			dir[0] = pos[0]; dir[1] = pos[1]; dir[2] = pos[2];
		} else if (type == GE_LIGHTTYPE_SPOT) {
			Normalize3(dir);
		} else {
			dir[0] = pos[0]; dir[1] = pos[1]; dir[2] = pos[2];
			Normalize3(dir);
		}
		s.lightPos[i][0] = pos[0]; s.lightPos[i][1] = pos[1]; s.lightPos[i][2] = pos[2];
		s.lightPos[i][3] = (float)type;
		s.lightDir[i][0] = dir[0]; s.lightDir[i][1] = dir[1]; s.lightDir[i][2] = dir[2];
		s.lightDir[i][3] = (float)gstate.getLightComputation(i);
		Color24ToFloat4(s.lightColor[i], gstate.getDiffuseColor(i), enabled ? 1.0f : 0.0f);
		Color24ToFloat4(s.lightAmbient[i], gstate.getLightAmbientColor(i), enabled ? 1.0f : 0.0f);
		Color24ToFloat4(s.lightSpecular[i], gstate.getSpecularColor(i), enabled ? 1.0f : 0.0f);
	}
	Color24ToFloat4(s.ambientColor, gstate.ambientcolor & 0xFFFFFF, gstate.getAmbientA() / 255.0f);
	Color24ToFloat4(s.materialAmbient, gstate.materialambient & 0xFFFFFF, gstate.getMaterialAmbientA() / 255.0f);
	Color24ToFloat4(s.materialDiffuse, gstate.getMaterialDiffuse(), 1.0f);
	Color24ToFloat4(s.materialSpecular, gstate.getMaterialSpecular(), gstate.getMaterialSpecularCoef());
	Color24ToFloat4(s.materialEmissive, gstate.getMaterialEmissive(), 1.0f);
	// Camera world position: -R^T * t of the render view matrix
	// (column-major 4x3, columns are basis vectors).
	float viewTemp[12];
	const float *view = GetRenderViewMatrix(viewTemp);
	for (int r = 0; r < 3; r++) {
		s.cameraPos[r] = -(view[r] * view[9] + view[3 + r] * view[10] + view[6 + r] * view[11]);
	}
	s.cameraPos[3] = gstate.isLightingEnabled() ? 1.0f : 0.0f;
	float projTemp[16];
	const float *proj = GetRenderProjMatrix(projTemp);
	s.projParams[0] = proj[0]; s.projParams[1] = proj[5];
	s.projParams[2] = proj[8]; s.projParams[3] = proj[9];
	s.lightState[0] = (float)gstate.getMaterialUpdate();
	s.lightState[1] = gstate.isUsingSecondaryColor() ? 1.0f : 0.0f;
	s.lightState[2] = hasVertexColor ? 1.0f : 0.0f;
	s.lightState[3] = 1.0f;
	std::lock_guard<std::mutex> guard(g_presentedMutex);
	g_lightRecording = s;
	g_lightRecordingValid = true;
}

bool AdvanceGetLightState(AdvanceLightState *out) {
	std::lock_guard<std::mutex> guard(g_presentedMutex);
	if (g_lightPresented.lightState[3] > 0.5f) {
		*out = g_lightPresented;
		return true;
	}
	if (g_lightRecordingValid) {
		*out = g_lightRecording;
		return true;
	}
	return false;
}

bool AdvanceDepthTrackingEnabled() {
	return g_advanceDepthTracking.load();
}

void AdvanceNoteDepthPrim(uint32_t vertTypeID) {
	if (!g_advanceDepthTracking.load()) {
		return;
	}
	const bool needNearFar = g_trackedNearRecording.load() <= 0.0f;
	// Prefer a lighting-enabled prim for the light snapshot: baked
	// world draws run with lighting off but the registers still
	// hold the scene sun; entities turn lighting on. Keep
	// re-snapshotting until a lit prim is seen this frame.
	bool needLights = true;
	{
		std::lock_guard<std::mutex> guard(g_presentedMutex);
		needLights = !g_lightRecordingValid || g_lightRecording.cameraPos[3] < 0.5f;
	}
	if (!needNearFar && !needLights) {
		return;
	}
	// Only a depth-writing, color-writing 3D prim carries the scene
	// projection: through/clear are 2D, sky/background draws often
	// disable depth write and use their own compressed projection,
	// and color-masked draws are prepasses.
	if (gstate.isModeThrough() || gstate.isModeClear() || !gstate.isDepthWriteEnabled()) {
		return;
	}
	if ((gstate.getColorMask() & 0xFFFFFF) == 0xFFFFFF) {
		return;
	}
	float projTemp[16];
	const float *renderProj = GetRenderProjMatrix(projTemp);
	float nearZ = 0.0f, farZ = 0.0f;
	if (ProjNearFar(renderProj, &nearZ, &farZ)) {
		if (needNearFar) {
			g_trackedNearRecording = nearZ;
			g_trackedFarRecording = farZ;
		}
		if (needLights && (needNearFar || gstate.isLightingEnabled())) {
			SnapshotLightState((vertTypeID & GE_VTYPE_COL_MASK) != GE_VTYPE_COL_NONE);
		}
	}
}

bool AdvanceGetTrackedNearFar(float *nearZ, float *farZ) {
	// Presented (flipped) values match the displayed frame; before
	// the first flip, the recording values are the best available.
	if (g_trackedNearPresented > 0.0f && g_trackedFarPresented > g_trackedNearPresented) {
		*nearZ = g_trackedNearPresented;
		*farZ = g_trackedFarPresented;
		return true;
	}
	if (g_trackedNearRecording > 0.0f && g_trackedFarRecording > g_trackedNearRecording) {
		*nearZ = g_trackedNearRecording;
		*farZ = g_trackedFarRecording;
		return true;
	}
	return false;
}

static uint32_t ReadIndex(const void *inds, int indexType, int i) {
	switch (indexType) {
	case GE_VTYPE_IDX_8BIT >> GE_VTYPE_IDX_SHIFT:
		return ((const u8 *)inds)[i];
	case GE_VTYPE_IDX_16BIT >> GE_VTYPE_IDX_SHIFT:
		return ((const u16_le *)inds)[i];
	case GE_VTYPE_IDX_32BIT >> GE_VTYPE_IDX_SHIFT:
		// PSP ignores the upper 16 bits (see GetIndexBounds); without the
		// mask a stray upper bit sends the reader far out of bounds.
		return ((const u32_le *)inds)[i] & 0xFFFF;
	default:
		return (uint32_t)i;
	}
}

// --- Alpha-test mask decoding -------------------------------------------
// The replay has no access to the game's GPU textures (they live in the
// texture cache with backend-specific handles and lifetimes), so the
// alpha plane is decoded on the CPU from PSP memory at capture time and
// baked into a pass/discard mask per texture. Only level 0 is decoded;
// mip selection is ignored (alpha-tested foliage is usually magnified
// or near 1:1, and a level-0 mask is still far closer than opaque).
// The mask tests texture alpha alone, i.e. primary (vertex/material)
// alpha is assumed 1, which holds for the common test-against-zero
// foliage case.

static int AlphaFrom16(GEPaletteFormat fmt, u16 c) {
	switch (fmt) {
	case GE_CMODE_16BIT_BGR5650: return 255;
	case GE_CMODE_16BIT_ABGR5551: return (c & 0x8000) ? 255 : 0;
	case GE_CMODE_16BIT_ABGR4444: return ((c >> 12) & 0xF) * 17;
	default: return 255;
	}
}

static bool AlphaTestPasses(int alpha, GEComparison func, int ref, int mask) {
	const int a = alpha & mask;
	const int r = ref & mask;
	switch (func) {
	case GE_COMP_NEVER: return false;
	case GE_COMP_ALWAYS: return true;
	case GE_COMP_EQUAL: return a == r;
	case GE_COMP_NOTEQUAL: return a != r;
	case GE_COMP_LESS: return a < r;
	case GE_COMP_LEQUAL: return a <= r;
	case GE_COMP_GREATER: return a > r;
	case GE_COMP_GEQUAL: return a >= r;
	default: return true;
	}
}

// Byte offset of texel (x, y)'s first byte, honoring GE swizzle
// (16-byte by 8-row blocks). bitsPerPixel may be 4 (CLUT4/DXT1).
static size_t TexelByteOffset(int x, int y, int bufw, int bitsPerPixel, bool swizzled) {
	const int rowBytes = bufw * bitsPerPixel / 8;
	const int byteX = x * bitsPerPixel / 8;
	if (!swizzled) {
		return (size_t)y * rowBytes + byteX;
	}
	const int blockX = byteX / 16;
	const int blockY = y / 8;
	return (size_t)blockY * rowBytes * 8 + (size_t)blockX * 128 + (y % 8) * 16 + (byteX % 16);
}

static int DecodeTexelAlpha(const u8 *tex, int x, int y, int bufw, GETextureFormat format,
		bool swizzled, const u32 *clutRaw) {
	static const int bitsPerPixel[11] = {16, 16, 16, 32, 4, 8, 16, 32, 4, 8, 8};
	const int bpp = bitsPerPixel[format];
	switch (format) {
	case GE_TFMT_5650:
		return 255;
	case GE_TFMT_5551:
	case GE_TFMT_4444: {
		const u16 c = *(const u16_le *)(tex + TexelByteOffset(x, y, bufw, bpp, swizzled));
		return AlphaFrom16(format == GE_TFMT_5551 ? GE_CMODE_16BIT_ABGR5551 : GE_CMODE_16BIT_ABGR4444, c);
	}
	case GE_TFMT_8888:
		return tex[TexelByteOffset(x, y, bufw, bpp, swizzled) + 3];
	case GE_TFMT_CLUT4:
	case GE_TFMT_CLUT8:
	case GE_TFMT_CLUT16:
	case GE_TFMT_CLUT32: {
		if (!clutRaw) {
			return -1;
		}
		u32 index;
		if (format == GE_TFMT_CLUT4) {
			const u8 b = tex[TexelByteOffset(x, y, bufw, bpp, swizzled)];
			index = (x & 1) ? (b >> 4) : (b & 0xF);
		} else if (format == GE_TFMT_CLUT8) {
			index = tex[TexelByteOffset(x, y, bufw, bpp, swizzled)];
		} else if (format == GE_TFMT_CLUT16) {
			index = *(const u16_le *)(tex + TexelByteOffset(x, y, bufw, bpp, swizzled));
		} else {
			index = *(const u32_le *)(tex + TexelByteOffset(x, y, bufw, bpp, swizzled));
		}
		index = gstate.transformClutIndex(index);
		const GEPaletteFormat palFmt = gstate.getClutPaletteFormat();
		if (palFmt == GE_CMODE_32BIT_ABGR8888) {
			if (index >= 512) {
				return -1;
			}
			return (clutRaw[index] >> 24) & 0xFF;
		}
		if (index >= 1024) {
			return -1;
		}
		return AlphaFrom16(palFmt, ((const u16 *)clutRaw)[index]);
	}
	case GE_TFMT_DXT1:
	case GE_TFMT_DXT3:
	case GE_TFMT_DXT5: {
		// Blocks are 4x4 texels; bufw is in texels.
		const int blockBytes = format == GE_TFMT_DXT1 ? 8 : 16;
		const int blocksPerRow = std::max(1, bufw / 4);
		// Swizzle operates on the byte stream in 16-byte by 8-row
		// blocks; a DXT block row is one byte row of
		// blocksPerRow * blockBytes.
		const int rowBytes = blocksPerRow * blockBytes;
		const int byteX = (x / 4) * blockBytes;
		const int byteY = y / 4;
		size_t blockOff;
		if (swizzled && rowBytes >= 16) {
			blockOff = (size_t)(byteY / 8) * rowBytes * 8 + (size_t)(byteX / 16) * 128 +
				(byteY % 8) * 16 + (byteX % 16);
		} else {
			blockOff = (size_t)byteY * rowBytes + byteX;
		}
		const u8 *block = tex + blockOff;
		const int tx = x % 4;
		const int ty = y % 4;
		if (format == GE_TFMT_DXT3) {
			const u8 b = block[ty * 2 + tx / 2];
			return ((tx & 1) ? (b >> 4) : (b & 0xF)) * 17;
		}
		if (format == GE_TFMT_DXT5) {
			const int a0 = block[0];
			const int a1 = block[1];
			int table[8];
			table[0] = a0;
			table[1] = a1;
			if (a0 > a1) {
				for (int i = 1; i <= 6; i++) {
					table[1 + i] = (a0 * (7 - i) + a1 * i) / 7;
				}
			} else {
				for (int i = 1; i <= 4; i++) {
					table[1 + i] = (a0 * (5 - i) + a1 * i) / 5;
				}
				table[6] = 0;
				table[7] = 255;
			}
			const int bitPos = (ty * 4 + tx) * 3;
			uint64_t bits = 0;
			for (int i = 0; i < 6; i++) {
				bits |= (uint64_t)block[2 + i] << (i * 8);
			}
			const int idx = (int)((bits >> bitPos) & 7);
			return table[idx];
		}
		// DXT1: 1-bit alpha when color0 <= color1 and index == 3.
		const u16 c0 = *(const u16_le *)block;
		const u16 c1 = *(const u16_le *)(block + 2);
		const int idx = (block[4 + ty] >> (tx * 2)) & 3;
		return (c0 <= c1 && idx == 3) ? 0 : 255;
	}
	default:
		return -1;
	}
}

// Cross-frame alpha mask cache. Decoding every alpha-tested texture
// from PSP memory every frame (plus repacking/reuploading the atlas)
// was the single biggest capture cost. Entries are keyed by texture
// address/format/CLUT sample/test state plus a spread sample of the
// texture bytes, so a texture whose contents change in place is
// re-decoded (a change that dodges all samples can go stale until the
// entry is evicted; masks only affect G-buffer discard, never color).
struct AdvanceAlphaCacheEntry {
	int result = -1;  // -1 no discard, -2 discard all, 0 = use tex
	std::shared_ptr<const AdvanceAlphaTexture> tex;
};
static std::unordered_map<uint64_t, AdvanceAlphaCacheEntry> g_alphaCache;
static std::deque<uint64_t> g_alphaCacheOrder;
static size_t g_alphaCacheTexels = 0;
static constexpr size_t MAX_ALPHA_CACHE_ENTRIES = 96;
static constexpr size_t MAX_ALPHA_CACHE_TEXELS = 2u << 20;

static void AlphaCacheInsert(uint64_t key, AdvanceAlphaCacheEntry entry) {
	auto it = g_alphaCache.find(key);
	if (it != g_alphaCache.end()) {
		if (it->second.tex) {
			g_alphaCacheTexels -= (size_t)it->second.tex->width * it->second.tex->height;
		}
		it->second = std::move(entry);
	} else {
		g_alphaCache.emplace(key, std::move(entry));
		g_alphaCacheOrder.push_back(key);
	}
	const auto &stored = g_alphaCache[key];
	if (stored.tex) {
		g_alphaCacheTexels += (size_t)stored.tex->width * stored.tex->height;
	}
	while (g_alphaCache.size() > MAX_ALPHA_CACHE_ENTRIES || g_alphaCacheTexels > MAX_ALPHA_CACHE_TEXELS) {
		if (g_alphaCacheOrder.empty()) {
			break;
		}
		const uint64_t evictKey = g_alphaCacheOrder.front();
		g_alphaCacheOrder.pop_front();
		auto evictIt = g_alphaCache.find(evictKey);
		if (evictIt == g_alphaCache.end() || evictKey == key) {
			continue;
		}
		if (evictIt->second.tex) {
			g_alphaCacheTexels -= (size_t)evictIt->second.tex->width * evictIt->second.tex->height;
		}
		g_alphaCache.erase(evictIt);
	}
}

// Returns alphaTexIndex for the current draw (-1 none, -2 discard all).
static int ResolveAlphaTexture(AdvanceCaptureFrame &frame, bool hasUV, bool forceAlphaMask = false) {
	// Blended textured draws without an alpha test (ui_mask, and
	// grass/flower cutout quads in quest areas) still have
	// transparent texels: the color pass blends them away, but
	// capture replayed the quad solid, so normal/vcolor showed
	// ghost rectangles and SSR/SSAO painted the whole quad.
	// Decode the alpha plane with a greater-than-zero test so
	// replay discards exactly the transparent texels. Opaque
	// blended geometry (texture alpha 255) masks all-pass and
	// is cached, so it costs one decode per texture.
	const bool forced = (forceAlphaMask || gstate.isAlphaBlendEnabled()) && !gstate.isAlphaTestEnabled();
	if (!hasUV || !gstate.isTextureMapEnabled() || !gstate.isTextureAlphaUsed() ||
			(!gstate.isAlphaTestEnabled() && !forced)) {
		return -1;
	}
	const GEComparison func = forced ? GE_COMP_GREATER : gstate.getAlphaTestFunction();
	if (func == GE_COMP_ALWAYS) {
		return -1;
	}
	if (func == GE_COMP_NEVER) {
		frame.alphaDraws++;
		return -2;
	}
	// DECAL keeps primary alpha; texture alpha never reaches the test.
	if (gstate.getTextureFunction() == GE_TEXFUNC_DECAL) {
		return -1;
	}
	const GETextureFormat format = gstate.getTextureFormat();
	if (format > GE_TFMT_DXT5 || format == GE_TFMT_5650) {
		return -1;  // No alpha channel to filter by.
	}
	const u32 texaddr = gstate.getTextureAddress(0);
	const int w = gstate.getTextureWidth(0);
	const int h = gstate.getTextureHeight(0);
	const int bufw = (int)GetTextureBufw(0, texaddr, format);
	const bool swizzled = gstate.isTextureSwizzled();
	if (!Memory::IsValidTextureAddress(texaddr) || w <= 0 || h <= 0 || w > 512 || h > 512 || bufw <= 0) {
		frame.alphaSkipped++;
		return -1;
	}
	const u32 *clutRaw = gstate.isTextureFormatIndexed() ? TextureCacheCommon::AdvanceCurrentClutRaw() : nullptr;
	if (gstate.isTextureFormatIndexed() && !clutRaw) {
		frame.alphaSkipped++;
		return -1;
	}

	// Dedupe within the frame by texture + CLUT + test state.
	uint64_t key = 1469598103934665603ull;
	auto mix = [&](uint64_t v) {
		key ^= v;
		key *= 1099511628211ull;
	};
	mix(texaddr);
	mix((uint64_t)format | ((uint64_t)w << 8) | ((uint64_t)h << 24) | ((uint64_t)bufw << 40) | (swizzled ? (1ull << 63) : 0));
	mix((uint64_t)gstate.clutformat | ((uint64_t)(uint32_t)func << 32) |
		((uint64_t)(forced ? 0 : gstate.getAlphaTestRef()) << 40) | ((uint64_t)(forced ? 0xFF : gstate.getAlphaTestMask()) << 48));
	if (clutRaw) {
		const u8 *clutBytes = (const u8 *)clutRaw;
		for (int i = 0; i < 1024; i += 64) {
			uint64_t v;
			memcpy(&v, clutBytes + i, 8);
			mix(v);
		}
	}
	for (size_t i = 0; i < frame.alphaTextures.size(); i++) {
		if (frame.alphaTextures[i]->key == key) {
			frame.alphaDraws++;
			return (int)i;
		}
	}
	if (frame.alphaTextures.size() >= 96) {
		frame.alphaSkipped++;
		return -1;
	}
	size_t totalTexels = 0;
	for (const auto &t : frame.alphaTextures) {
		totalTexels += (size_t)t->width * t->height;
	}
	if (totalTexels + (size_t)w * h > (2u << 20)) {
		frame.alphaSkipped++;
		return -1;
	}

	static const int bitsPerPixel[11] = {16, 16, 16, 32, 4, 8, 16, 32, 4, 8, 8};
	const size_t rowBytes = (size_t)bufw * bitsPerPixel[format] / 8;
	const size_t texSize = rowBytes * ((h + 7) & ~7) + 128;
	const u8 *tex = Memory::GetPointerRangeOrException(texaddr, (u32)texSize);
	if (!tex) {
		frame.alphaSkipped++;
		return -1;
	}
	// Content sample: spread reads over the texture bytes. Cheap
	// (256 reads) next to decoding w*h texels, and catches in-place
	// texture updates at the same address.
	{
		const size_t sampleBytes = std::min(texSize, rowBytes * (size_t)h);
		const size_t stride = std::max<size_t>(8, (sampleBytes / 256) & ~(size_t)7);
		for (size_t off = 0; off + 8 <= sampleBytes; off += stride) {
			uint64_t v;
			memcpy(&v, tex + off, 8);
			mix(v + off);
		}
		mix(sampleBytes);
	}
	// The frame dedup above used the pre-sample key; re-check with the
	// full key, then the cross-frame cache.
	for (size_t i = 0; i < frame.alphaTextures.size(); i++) {
		if (frame.alphaTextures[i]->key == key) {
			frame.alphaDraws++;
			return (int)i;
		}
	}
	auto cacheIt = g_alphaCache.find(key);
	if (cacheIt != g_alphaCache.end()) {
		frame.alphaCacheHits++;
		// Refresh LRU position: eviction order was insertion-only,
		// so hot masks got evicted and re-decoded (perf churn, and
		// with the per-frame cap, masks popping in/out).
		auto orderIt = std::find(g_alphaCacheOrder.begin(), g_alphaCacheOrder.end(), key);
		if (orderIt != g_alphaCacheOrder.end()) {
			g_alphaCacheOrder.erase(orderIt);
			g_alphaCacheOrder.push_back(key);
		}
		if (cacheIt->second.result != 0) {
			if (cacheIt->second.result == -2) {
				frame.alphaDraws++;
			}
			return cacheIt->second.result;
		}
		frame.alphaTextures.push_back(cacheIt->second.tex);
		frame.alphaDraws++;
		return (int)frame.alphaTextures.size() - 1;
	}
	frame.alphaCacheMisses++;

	AdvanceAlphaTexture alphaTex;
	alphaTex.key = key;
	alphaTex.width = w;
	alphaTex.height = h;
	alphaTex.passMask.resize((size_t)w * h);
	const int ref = forced ? 0 : gstate.getAlphaTestRef();
	const int mask = forced ? 0xFF : gstate.getAlphaTestMask();
	bool anyDiscard = false;
	bool anyPass = false;
	for (int y = 0; y < h; y++) {
		for (int x = 0; x < w; x++) {
			const int a = DecodeTexelAlpha(tex, x, y, bufw, format, swizzled, clutRaw);
			if (a < 0) {
				frame.alphaSkipped++;
				return -1;
			}
			const bool pass = AlphaTestPasses(a, func, ref, mask);
			alphaTex.passMask[(size_t)y * w + x] = pass ? 255 : 0;
			anyDiscard = anyDiscard || !pass;
			anyPass = anyPass || pass;
		}
	}
	if (!anyDiscard) {
		AlphaCacheInsert(key, AdvanceAlphaCacheEntry{-1, nullptr});
		return -1;  // Fully opaque under this test; no discard needed.
	}
	if (!anyPass) {
		AlphaCacheInsert(key, AdvanceAlphaCacheEntry{-2, nullptr});
		frame.alphaDraws++;
		return -2;
	}
	auto sharedTex = std::make_shared<const AdvanceAlphaTexture>(std::move(alphaTex));
	AlphaCacheInsert(key, AdvanceAlphaCacheEntry{0, sharedTex});
	frame.alphaTextures.push_back(sharedTex);
	frame.alphaDraws++;
	return (int)frame.alphaTextures.size() - 1;
}

// Record a through-mode UI/HUD prim for ui_mask. Positions are
// PSP screen pixels; rectangles expand to two triangles. Sky and
// 3D background never reach here (not through-mode), so they
// stay 0 in the mask.
static void AdvanceCaptureRecordUIPrim(AdvanceCaptureFrame &frame, const void *verts, const void *inds,
		GEPrimitiveType prim, int vertexCount, const VertexDecoder *dec, uint32_t vertTypeID) {
	if (frame.uiVerts.size() > 262144) {
		return;
	}
	u16 lowerBound = 0, upperBound = 0;
	GetIndexBounds(inds, vertexCount, vertTypeID, &lowerBound, &upperBound);
	const int decodeCount = (int)upperBound - (int)lowerBound + 1;
	const int stride = dec->GetDecVtxFmt().stride;
	static thread_local std::vector<u8> decoded;
	if (decoded.size() < (size_t)decodeCount * stride + 64) {
		decoded.resize((size_t)decodeCount * stride + 64);
	}
	const UVScale uvScale = LoadUVScaleOffset(gstate);
	dec->DecodeVerts(decoded.data(), (const u8 *)verts + (size_t)lowerBound * dec->VertexSize(), &uvScale, decodeCount);
	VertexReader reader(decoded.data(), dec->GetDecVtxFmt(), (int)vertTypeID);
	const int alphaTexIndex = ResolveAlphaTexture(frame, reader.hasUV(), true);
	const int rtWidth = gstate_c.curRTWidth > 0 ? (int)gstate_c.curRTWidth : 480;
	const int rtHeight = gstate_c.curRTHeight > 0 ? (int)gstate_c.curRTHeight : 272;
	const int indexType = (vertTypeID & GE_VTYPE_IDX_MASK) >> GE_VTYPE_IDX_SHIFT;
	auto readVert = [&](int srcIndex, AdvanceCaptureVertexCompact &v) {
		srcIndex = std::max((int)lowerBound, std::min((int)upperBound, srcIndex));
		reader.Goto(srcIndex - lowerBound);
		float pos[3];
		reader.ReadPosThrough(pos);
		v = {};
		v.clip[0] = (pos[0] / (float)rtWidth) * 2.0f - 1.0f;
		v.clip[1] = (pos[1] / (float)rtHeight) * 2.0f - 1.0f;
		v.clip[2] = 0.0f;
		v.clip[3] = 1.0f;
		if (reader.hasUV()) {
			reader.ReadUV(v.uv);
			// Through-mode uv is in texels, not normalized.
			const int texW = gstate.getTextureWidth(0);
			const int texH = gstate.getTextureHeight(0);
			if (texW > 0) v.uv[0] /= (float)texW;
			if (texH > 0) v.uv[1] /= (float)texH;
		}
		// Mask weight in normal.x: vertex/material alpha, so a
		// fullscreen transparent overlay quad does not mask the
		// whole frame.
		float alpha = gstate.getMaterialAmbientA() / 255.0f;
		if ((vertTypeID & GE_VTYPE_COL_MASK) != GE_VTYPE_COL_NONE) {
			float color[4];
			reader.ReadColor0(color);
			alpha *= color[3];
		}
		v.normal[0] = alpha;
	};
	AdvanceCaptureDraw draw;
	draw.start = (uint32_t)frame.uiVerts.size();
	draw.framebufAddr = gstate.getFrameBufRawAddress();
	draw.rtWidth = rtWidth;
	draw.rtHeight = rtHeight;
	draw.alphaTexIndex = alphaTexIndex;
	draw.alphaClampS = gstate.isTexCoordClampedS();
	draw.alphaClampT = gstate.isTexCoordClampedT();
	auto idx = [&](int i) { return (int)ReadIndex(inds, indexType, i); };
	if (prim == GE_PRIM_RECTANGLES) {
		for (int i = 0; i + 1 < vertexCount; i += 2) {
			AdvanceCaptureVertexCompact a, b;
			readVert(idx(i), a);
			readVert(idx(i + 1), b);
			AdvanceCaptureVertexCompact c = b, d = a;
			c.clip[0] = a.clip[0]; c.uv[0] = a.uv[0];
			d.clip[0] = b.clip[0]; d.uv[0] = b.uv[0];
			frame.uiVerts.push_back(a);
			frame.uiVerts.push_back(d);
			frame.uiVerts.push_back(c);
			frame.uiVerts.push_back(d);
			frame.uiVerts.push_back(b);
			frame.uiVerts.push_back(c);
		}
	} else if (prim == GE_PRIM_TRIANGLES) {
		for (int i = 0; i + 2 < vertexCount; i += 3) {
			for (int j = 0; j < 3; j++) {
				AdvanceCaptureVertexCompact v;
				readVert(idx(i + j), v);
				frame.uiVerts.push_back(v);
			}
		}
	} else if (prim == GE_PRIM_TRIANGLE_STRIP || prim == GE_PRIM_TRIANGLE_FAN) {
		for (int i = 2; i < vertexCount; i++) {
			const int a = prim == GE_PRIM_TRIANGLE_FAN ? 0 : i - 2;
			for (int j : {a, i - 1, i}) {
				AdvanceCaptureVertexCompact v;
				readVert(idx(j), v);
				frame.uiVerts.push_back(v);
			}
		}
	} else {
		return;
	}
	draw.count = (uint32_t)frame.uiVerts.size() - draw.start;
	if (draw.count > 0) {
		frame.uiDraws.push_back(draw);
		frame.uiRecordedDraws++;
	}
}

static void AdvanceCaptureRecordPrimImpl(const void *verts, const void *inds, GEPrimitiveType prim,
	int vertexCount, const VertexDecoder *dec, uint32_t vertTypeID, bool clockwise) {
	if (!dec || vertexCount <= 0) {
		return;
	}
	const uint32_t needs = g_advanceNeeds.load();
	const bool needNormal = (needs & ADVANCE_NEED_NORMAL) != 0;
	const bool needMaterial = (needs & ADVANCE_NEED_MATERIAL) != 0;
	const bool needVColor = (needs & ADVANCE_NEED_VCOLOR) != 0;
	const bool compact = !needMaterial && !needVColor;
	AdvanceCaptureFrame &frame = g_recordingFrame;

	// Classification: only opaque-ish 3D triangles enter the G-buffer.
	// Through-mode is 2D/HUD, clear mode is clears, rectangles are
	// sprites/blits. Draws with neither depth test nor depth write are
	// overlays. Blended draws are skipped when their alpha can actually
	// be below 1 (material/vertex/texture alpha); fully opaque blended
	// draws (common for foliage with alpha test) are kept.
	const bool isTrianglePrim = prim == GE_PRIM_TRIANGLES || prim == GE_PRIM_TRIANGLE_STRIP || prim == GE_PRIM_TRIANGLE_FAN;
	if ((needs & ADVANCE_NEED_UIMASK) && gstate.isModeThrough() && !gstate.isModeClear() &&
			(isTrianglePrim || prim == GE_PRIM_RECTANGLES)) {
		AdvanceCaptureRecordUIPrim(frame, verts, inds, prim, vertexCount, dec, vertTypeID);
		return;
	}
	if (!isTrianglePrim || gstate.isModeThrough() || gstate.isModeClear()) {
		frame.skippedDraws++;
		frame.skippedThroughOrClear++;
		return;
	}
	// Only depth-writing, depth-tested geometry enters the buffer.
	// Draws without depth write (skybox/background fill, glow,
	// painter-ordered layers, decals) or without depth test
	// (always-on-top) are not occluding physical surfaces: replaying
	// them parked at far covered the sky with huge flat polygons
	// whose normals flipped as coverage traded in motion. The
	// normal buffer must contain exactly the surfaces that wrote
	// the presentation depth attachment. If a game painter-sorts
	// its whole world without depth writes, capture comes up empty
	// and the caller falls back to reconstruction.
	if (!gstate.isDepthWriteEnabled() || !gstate.isDepthTestEnabled() ||
			gstate.getDepthTestFunction() == GE_COMP_ALWAYS) {
		frame.skippedDraws++;
		frame.skippedNoDepth++;
		return;
	}
	// Color fully masked off: a depth/stencil prepass (shadow map,
	// depth prepass, stencil volume). It writes no visible surface,
	// and replaying it puts a second copy of the geometry in the
	// G-buffer at the same depth, often with the opposite cull mode
	// (front-face culling for shadow acne), so large areas flipped
	// normal hue as the two copies traded the depth tie in motion.
	if ((gstate.getColorMask() & 0xFFFFFF) == 0xFFFFFF) {
		frame.skippedDraws++;
		frame.skippedColorMask++;
		return;
	}
	const bool hasVertexColor = (vertTypeID & GE_VTYPE_COL_MASK) != GE_VTYPE_COL_NONE;
	// Translucent textured layers: alpha blending with an alpha test
	// that passes every texel (GEQUAL ref 0, or ALWAYS) means the
	// texture alpha is the coverage, and the color pass blends the
	// layer over what is behind it. The sky dome in the MHP2G
	// village is exactly this (textured, depth-writing, alpha test
	// GEQUAL ref 0, texture alpha 0..222 with 93% of texels below
	// half), as are its haze bands; capturing them filled the
	// normal/vcolor buffers with opaque slabs over the sky, because
	// the alpha mask quite correctly discarded nothing under that
	// test. The mountain ring behind them is a different draw
	// (alpha test GEQUAL ref 128, opaque texture) and stays. Like
	// no-depth-write draws, a translucent layer is not the occluding
	// physical surface, so it stays out of the G-buffer and sky
	// reads vec4(0). Cutout draws (ref above 0) are unaffected.
	if (gstate.isAlphaBlendEnabled() && gstate.isTextureMapEnabled() && gstate.isTextureAlphaUsed() &&
			gstate.isAlphaTestEnabled() &&
			(gstate.getAlphaTestFunction() == GE_COMP_ALWAYS ||
				(gstate.getAlphaTestFunction() == GE_COMP_GEQUAL && gstate.getAlphaTestRef() == 0))) {
		frame.skippedDraws++;
		frame.skippedBlended++;
		return;
	}
	if (gstate.isAlphaBlendEnabled()) {
		const bool identityBlend = gstate.getBlendFuncA() == GE_SRCBLEND_FIXA && gstate.getFixA() == 0xFFFFFF &&
			gstate.getBlendFuncB() == GE_DSTBLEND_FIXB && gstate.getFixB() == 0;
		// Many games leave standard alpha blending enabled for opaque
		// geometry (vertex colors present, texture alpha used) and rely
		// on alpha == 1. Skipping those empties the G-buffer. Transparent
		// draws normally disable depth writes, so only skip blended
		// draws that don't write depth, or whose material alpha is
		// explicitly below full and actually feeds the output alpha.
		const bool materialAlphaBlends = gstate.getMaterialAmbientA() < 255 &&
			(!hasVertexColor || (gstate.getMaterialUpdate() & 1));
		if (!identityBlend && (!gstate.isDepthWriteEnabled() || materialAlphaBlends)) {
			frame.skippedDraws++;
			frame.skippedBlended++;
			return;
		}
	}

	// Expanded triangle vertex count.
	int triVerts = 0;
	if (prim == GE_PRIM_TRIANGLES) {
		triVerts = vertexCount - (vertexCount % 3);
	} else {
		triVerts = std::max(0, vertexCount - 2) * 3;
	}
	if (triVerts <= 0) {
		return;
	}
	if (frame.vertCount() + (size_t)triVerts > MAX_CAPTURE_VERTS) {
		frame.overflowed = true;
		frame.skippedDraws++;
		return;
	}

	// Decode the referenced vertex range with the regular decoder
	// (skinning/morphing included when the decoder does it in decode).
	u16 lowerBound = 0;
	u16 upperBound = 0;
	GetIndexBounds(inds, vertexCount, vertTypeID, &lowerBound, &upperBound);
	const int decodeCount = (int)upperBound - (int)lowerBound + 1;
	const int stride = dec->GetDecVtxFmt().stride;
	// Reused scratch: allocating the decode buffer per draw was a
	// malloc/free pair for every prim in the scene.
	static thread_local std::vector<u8> decoded;
	if (decoded.size() < (size_t)decodeCount * stride + 64) {
		decoded.resize((size_t)decodeCount * stride + 64);
	}
	const UVScale uvScale = LoadUVScaleOffset(gstate);
	dec->DecodeVerts(decoded.data(), (const u8 *)verts + (size_t)lowerBound * dec->VertexSize(), &uvScale, decodeCount);
	VertexReader reader(decoded.data(), dec->GetDecVtxFmt(), (int)vertTypeID);
	const bool hasNormal = reader.hasNormal();
	const bool hasUV = reader.hasUV();
	// Resolve alpha before emitting so uv is only read when a mask
	// actually needs it.
	const int alphaTexIndex = ResolveAlphaTexture(frame, hasUV);
	const bool needUV = alphaTexIndex != -1;

	// Render with the same matrices the color pass uses. The 3D camera
	// hacks (field of view, projection aspect ratio, camera offsets)
	// only exist in GetRenderProjMatrix/GetRenderViewMatrix, not in the
	// raw GE registers; using gstate.projMatrix/viewMatrix here made
	// the G-buffer ignore the hack's squish/stretch while the color
	// image followed it. Aspect cheats write the GE registers
	// themselves, so they flow through both paths identically.
	float viewTemp[12];
	float projTemp[16];
	const float *renderView = GetRenderViewMatrix(viewTemp);
	const float *renderProj = GetRenderProjMatrix(projTemp);
	if (gstate_c.cameraChanged) {
		frame.cameraHack = true;
	}

	float nearZ = 0.0f, farZ = 0.0f;
	const bool hasNearFar = ProjNearFar(renderProj, &nearZ, &farZ);
	if (hasNearFar && frame.nearZ == 0.0f) {
		frame.nearZ = nearZ;
		frame.farZ = farZ;
	}

	// Material: diffuse (or vertex color when materialupdate selects it),
	// specular luminance as the mask. Texture albedo is not sampled in
	// this phase; uv is recorded for that future pass.
	const u32 diffuse = gstate.getMaterialDiffuse();
	const u32 specular = gstate.getMaterialSpecular();
	const float matDiffuse[3] = {
		(diffuse & 0xFF) / 255.0f,
		((diffuse >> 8) & 0xFF) / 255.0f,
		((diffuse >> 16) & 0xFF) / 255.0f,
	};
	const float specMask = Clamp01(((specular & 0xFF) + ((specular >> 8) & 0xFF) + ((specular >> 16) & 0xFF)) / (3.0f * 255.0f));
	const bool diffuseFromVertex = hasVertexColor && (gstate.getMaterialUpdate() & 2);

	// GE depth state. The color pass does not order by raw clip z:
	// screen depth is clipZ/w * vpZScale + vpZCenter (0..65535),
	// clamped to the depth range, and compared with the depth test
	// function. Sky/background/mountain draws routinely use a
	// compressed or offset Z viewport (or a depth range pinned to
	// max) to sit behind the world; replaying raw clip z put those
	// huge polygons in front of the terrain, flipping coverage as
	// the camera moved. Replay depth below is the GE depth itself,
	// normalized, so ordering matches the color pass.
	const float vpZScale = gstate.getViewportZScale();
	const float vpZCenter = gstate.getViewportZCenter();
	const float depthRangeMin = (float)gstate.getDepthRangeMin();
	const float depthRangeMax = (float)gstate.getDepthRangeMax();
	const bool depthClip = gstate.isDepthClipEnabled();
	const GEComparison depthFunc = gstate.getDepthTestFunction();
	const bool depthWrite = gstate.isDepthWriteEnabled();
	const bool reversedDepthFunc = depthFunc == GE_COMP_GEQUAL || depthFunc == GE_COMP_GREATER;
	const bool alwaysDepth = !gstate.isDepthTestEnabled() || depthFunc == GE_COMP_ALWAYS;
	const float vpScaleX = gstate.getViewportXScale();
	const float vpScaleY = gstate.getViewportYScale();
	const float vpCenterX = gstate.getViewportXCenter();
	const float vpCenterY = gstate.getViewportYCenter();
	const int rtWidth = gstate_c.curRTWidth > 0 ? (int)gstate_c.curRTWidth : 480;
	const int rtHeight = gstate_c.curRTHeight > 0 ? (int)gstate_c.curRTHeight : 272;
	const float rtOffsetX = (float)gstate_c.curRTOffsetX;
	const float rtOffsetY = (float)gstate_c.curRTOffsetY;

	const int indexType = (vertTypeID & GE_VTYPE_IDX_MASK) >> GE_VTYPE_IDX_SHIFT;
	// Returns true when the vertex carried a usable normal. viewPosOut
	// gets the view-space position so emitTri can derive a face normal
	// for geometry without vertex normals (most world geometry in
	// baked-lighting games; only entities tend to carry normals).
	// Draw-order depth bias: later draws win exact/near depth ties
	// deterministically (decals/roads layered on ground), instead
	// of the winner flipping with subpixel sampling in motion.
	// Four D24 steps per recorded draw, capped: one step rounded
	// to a tie at some depths and the winner flipped in motion.
	const float depthBias = std::min(frame.recordedDraws, 2000) * 2.4e-7f;
	auto emitVertex = [&](int srcIndex, float viewPosOut[3]) -> bool {
		if (srcIndex < (int)lowerBound || srcIndex > (int)upperBound) {
			srcIndex = std::max((int)lowerBound, std::min((int)upperBound, srcIndex));
		}
		reader.Goto(srcIndex - lowerBound);
		float pos[3];
		reader.ReadPosNonThrough(pos);
		float world[3], view[3];
		Transform43(world, pos, gstate.worldMatrix, 1.0f);
		Transform43(view, world, renderView, 1.0f);
		viewPosOut[0] = view[0];
		viewPosOut[1] = view[1];
		viewPosOut[2] = view[2];

		// Projection (column-major 4x4).
		const float *p = renderProj;
		float clip[4];
		for (int i = 0; i < 4; i++) {
			clip[i] = p[i] * view[0] + p[4 + i] * view[1] + p[8 + i] * view[2] + p[12 + i];
		}
		const float w = clip[3];
		const float recipW = w != 0.0f ? 1.0f / w : 0.0f;

		// GE viewport transform into PSP pixel coords, then to NDC in the
		// same orientation phase 2a's buffers used (uv v grows with
		// screen y), so sampler3/4 line up with sampler1. The viewport
		// center lives in the 4096x4096 GE coordinate space, so the
		// raster offset (~2048) must come off first, exactly like
		// VertexShaderGenerator does (outPos.xy -= u_rasterOffset).
		// Without this every vertex lands at NDC ~8 and is clipped,
		// leaving an all-clear G-buffer.
		const float screenX = clip[0] * recipW * vpScaleX + vpCenterX - gstate.getOffsetX();
		const float screenY = clip[1] * recipW * vpScaleY + vpCenterY - gstate.getOffsetY();
		const float ndcX = ((screenX + rtOffsetX) / (float)rtWidth) * 2.0f - 1.0f;
		const float ndcY = ((screenY + rtOffsetY) / (float)rtHeight) * 2.0f - 1.0f;
		// Homogeneous replay clip x/y, computed affine in clip coords
		// WITHOUT dividing by w. The ndcX * w form above is the same
		// algebra, but for a vertex near or behind the near plane
		// (w ~ 0 or negative, routine for foreground ground extending
		// under the camera) clip/w explodes and multiplying back by w
		// loses all float precision: the triangle smeared across the
		// screen as a huge facing-normal polygon covering the ground,
		// flipping coverage in motion (the village normal flicker).
		// ndcX * w = clip[0] * (2*vpScaleX/rtWidth)
		//          + w * (2*(vpCenterX - offsetX + rtOffsetX)/rtWidth - 1).
		const float replayClipX = clip[0] * (2.0f * vpScaleX / (float)rtWidth) +
			w * (2.0f * (vpCenterX - gstate.getOffsetX() + rtOffsetX) / (float)rtWidth - 1.0f);
		const float replayClipY = clip[1] * (2.0f * vpScaleY / (float)rtHeight) +
			w * (2.0f * (vpCenterY - gstate.getOffsetY() + rtOffsetY) / (float)rtHeight - 1.0f);

		// Replay clip z (homogeneous, i.e. already multiplied by w).
		// GE depth = clipZ/w * vpZScale + vpZCenter, so GE depth * w
		// = clipZ * vpZScale + vpZCenter * w: affine in clip coords,
		// which keeps GPU clipping correct for triangles crossing
		// the near plane. The old code clamped raw depth to 0..1
		// before multiplying by w, which broke homogeneity: a vertex
		// behind the camera got its z sign flipped and the clipped
		// triangle smeared across the screen as a huge flat polygon.
		float replayClipZ;
		if (alwaysDepth || !depthWrite) {
			// Drawn regardless of depth, or without writing depth
			// (sky/background fill, glow, painter-ordered layers):
			// park it at far so depth-writing surfaces always win
			// the G-buffer, whatever order the game drew it in.
			// Among themselves LESS_EQUAL keeps painter order.
			replayClipZ = w;
		} else {
			float geDepthTimesW = clip[2] * vpZScale + vpZCenter * w;
			if (w > 0.0f) {
				// Depth range clamp, like the color pass (min/max
				// clipping, plus 0..65535 when depth clip is on).
				float geDepth = geDepthTimesW / w;
				float lo = depthRangeMin;
				float hi = depthRangeMax;
				if (depthClip) {
					lo = std::max(lo, 0.0f);
					hi = std::min(hi, 65535.0f);
				}
				geDepth = std::max(lo, std::min(hi, geDepth));
				geDepthTimesW = geDepth * w;
			}
			replayClipZ = geDepthTimesW / 65535.0f;
			if (reversedDepthFunc) {
				// Game compares with GEQUAL/GREATER (reversed
				// depth): flip so replay LESS_EQUAL orders the
				// same way.
				replayClipZ = w - replayClipZ;
			}
			replayClipZ -= depthBias * w;
		}

		// View-space distance: camera looks down -Z in GE view space
		// for standard projections (proj[11] == -1).
		const float viewDist = p[11] < 0.0f ? -view[2] : view[2];
		float linearDepth = 0.0f;
		if (hasNearFar) {
			// Always carried in normal.w, even in hybrid mode where
			// sampler3 comes from presentation: the replay passes
			// use it to classify sky/background geometry (see
			// the backdrop classification in emitTri).
			// Log-encoded depth: log(dist/near) / log(256), the
			// same encoding the presentation depth pass writes.
			// Linear normalized depth in an RGBA8 texture quantizes
			// a whole village into the first few codes when the far
			// plane is infinite/tight. Unclamped: clamping
			// per-vertex breaks interpolation across the near plane.
			// Consumers clamp; the histogram filters extremes.
			linearDepth = std::log(std::max(viewDist, nearZ * 0.001f) / nearZ) / std::log(256.0f);
		} else {
			// No usable near/far (orthographic/custom proj): fall back
			// to raw depth so the buffer still shows structure.
			linearDepth = Clamp01(clip[2] * recipW * 0.5f + 0.5f);
		}

		float viewNormal[3] = {0.0f, 0.0f, 1.0f};
		bool validNormal = false;
		if (hasNormal && needNormal) {
			float nrm[3], worldNrm[3];
			reader.ReadNrm(nrm);
			Transform43(worldNrm, nrm, gstate.worldMatrix, 0.0f);
			Transform43(viewNormal, worldNrm, renderView, 0.0f);
			const float len = std::sqrt(viewNormal[0] * viewNormal[0] + viewNormal[1] * viewNormal[1] + viewNormal[2] * viewNormal[2]);
			if (len > 0.0001f) {
				viewNormal[0] /= len;
				viewNormal[1] /= len;
				viewNormal[2] /= len;
				validNormal = true;
			} else {
				viewNormal[0] = 0.0f;
				viewNormal[1] = 0.0f;
				viewNormal[2] = 1.0f;
			}
		}
		if (!validNormal && needNormal) {
			frame.noNormalVerts++;
		}

		float color[4] = {1.0f, 1.0f, 1.0f, 1.0f};
		if (hasVertexColor && (needMaterial || needVColor)) {
			reader.ReadColor0(color);
		}
		float uv[2] = {0.0f, 0.0f};
		if (hasUV && needUV) {
			reader.ReadUV(uv);
		}

		AdvanceCaptureVertex v{};
		v.clip[0] = replayClipX;
		v.clip[1] = replayClipY;
		v.clip[2] = replayClipZ;
		v.clip[3] = w;
		v.normal[0] = viewNormal[0];
		v.normal[1] = viewNormal[1];
		v.normal[2] = viewNormal[2];
		v.normal[3] = linearDepth;
		if (diffuseFromVertex) {
			v.material[0] = color[0];
			v.material[1] = color[1];
			v.material[2] = color[2];
		} else {
			v.material[0] = matDiffuse[0];
			v.material[1] = matDiffuse[1];
			v.material[2] = matDiffuse[2];
		}
		v.material[3] = specMask;
		v.vertexColor[0] = color[0];
		v.vertexColor[1] = color[1];
		v.vertexColor[2] = color[2];
		v.vertexColor[3] = color[3];
		v.uv[0] = uv[0];
		v.uv[1] = uv[1];
		if (w > 0.0f && ndcX >= -1.0f && ndcX <= 1.0f && ndcY >= -1.0f && ndcY <= 1.0f) {
			frame.insideVerts++;
			// Depth histogram is accumulated per-triangle, weighted
			// by screen area, in emitTri: per-vertex weighting let
			// dense small geometry (and sky verts at depth 1) skew
			// the auto range while huge terrain triangles, which
			// cover most pixels, barely counted. That kept the
			// depth view washed white.
		}
		if (compact) {
			AdvanceCaptureVertexCompact cv;
			memcpy(cv.clip, v.clip, sizeof(cv.clip));
			memcpy(cv.normal, v.normal, sizeof(cv.normal));
			cv.uv[0] = v.uv[0];
			cv.uv[1] = v.uv[1];
			frame.vertsCompact.push_back(cv);
		} else {
			frame.verts.push_back(v);
		}
		return validNormal;
	};

	// Per-draw vertex cache: strips/fans/indexed draws reference the
	// same source vertex many times (a strip vertex feeds ~3
	// triangles), and the transform+normal math above is the capture
	// hot loop. Cache the emitted vertex per source index and copy it
	// on reuse; insideVerts/noNormalVerts were already counted on the
	// first emit, so count them again for the copies to keep the
	// frame statistics comparable.
	struct CachedEmit {
		AdvanceCaptureVertex v;
		float viewPos[3];
		bool validNormal;
		bool inside;
		int stamp;
	};
	static thread_local std::vector<CachedEmit> emitCache;
	static thread_local int emitCacheStamp = 0;
	if ((int)emitCache.size() < decodeCount) {
		emitCache.resize(decodeCount);
	}
	if (emitCacheStamp > 1000000000) {
		for (auto &entry : emitCache) {
			entry.stamp = 0;
		}
		emitCacheStamp = 0;
	}
	const int curStamp = ++emitCacheStamp;
	auto emitVertexCached = [&](int srcIndex, float viewPosOut[3]) -> bool {
		const int clamped = std::max((int)lowerBound, std::min((int)upperBound, srcIndex));
		CachedEmit &cached = emitCache[clamped - lowerBound];
		if (cached.stamp == curStamp) {
			viewPosOut[0] = cached.viewPos[0];
			viewPosOut[1] = cached.viewPos[1];
			viewPosOut[2] = cached.viewPos[2];
			if (cached.inside) {
				frame.insideVerts++;
			}
			if (!cached.validNormal && needNormal) {
				frame.noNormalVerts++;
			}
			if (compact) {
				AdvanceCaptureVertexCompact cv;
				memcpy(cv.clip, cached.v.clip, sizeof(cv.clip));
				memcpy(cv.normal, cached.v.normal, sizeof(cv.normal));
				cv.uv[0] = cached.v.uv[0];
				cv.uv[1] = cached.v.uv[1];
				frame.vertsCompact.push_back(cv);
			} else {
				frame.verts.push_back(cached.v);
			}
			return cached.validNormal;
		}
		const size_t beforeInside = (size_t)frame.insideVerts;
		const bool valid = emitVertex(clamped, viewPosOut);
		cached.viewPos[0] = viewPosOut[0];
		cached.viewPos[1] = viewPosOut[1];
		cached.viewPos[2] = viewPosOut[2];
		cached.validNormal = valid;
		cached.inside = (size_t)frame.insideVerts > beforeInside;
		cached.stamp = curStamp;
		if (compact) {
			const AdvanceCaptureVertexCompact &cv = frame.vertsCompact.back();
			memcpy(cached.v.clip, cv.clip, sizeof(cv.clip));
			memcpy(cached.v.normal, cv.normal, sizeof(cv.normal));
			cached.v.uv[0] = cv.uv[0];
			cached.v.uv[1] = cv.uv[1];
		} else {
			cached.v = frame.verts.back();
		}
		return valid;
	};

	// Emit one triangle, filling any missing vertex normals with the
	// geometric face normal (view space, oriented toward the camera).
	// Smooth entity normals are kept untouched.
	// Backfaces are culled here by the GE cull state: replay draws
	// with no culling and LESS_EQUAL, so the underside/back faces of
	// world geometry z-fought the front faces and large areas flipped
	// hue between frames in motion. Keep rules mirror the software
	// rasterizer (BinManager::AddTriangle + TransformUnit::SendTriangle):
	// in screen space (x right, y down) GE_CULL_CCW keeps signed
	// area > 0 and GE_CULL_CW keeps signed area < 0. Triangles with a
	// vertex behind the camera (w <= 0) are kept; their screen area
	// is meaningless before clipping.
	const bool cullEnabled = gstate.isCullEnabled();
	// Effective cull mode for this prim. Inside a joined batch,
	// GE_CMD_CULL only updates a local in GPUCommonHW, not
	// gstate, so gstate.getCullMode() still holds the batch's
	// first mode and "clockwise" says whether this prim's mode
	// matches it. Reading gstate alone kept/dropped the wrong
	// faces for prims after a cull flip inside the batch.
	const GECullMode cullMode = clockwise ? gstate.getCullMode()
		: (gstate.getCullMode() == GE_CULL_CCW ? GE_CULL_CW : GE_CULL_CCW);
	// Smooth face normals: accumulate area-weighted face normals
	// per source vertex within this prim and patch the emitted
	// verts afterwards. Flat per-triangle normals made world
	// geometry a mosaic of facets whose edges shimmered in
	// motion; shared-vertex smoothing is far more stable (hard
	// edges round off, acceptable for a normal buffer).
	struct SmoothPatch { size_t vertPos; int srcSlot; };
	static thread_local std::vector<SmoothPatch> smoothPatches;
	static thread_local std::vector<std::array<float, 3>> smoothAccum;
	static thread_local std::vector<int> smoothTouched;
	smoothPatches.clear();
	smoothTouched.clear();
	if ((int)smoothAccum.size() < decodeCount) {
		smoothAccum.resize(decodeCount, {0.0f, 0.0f, 0.0f});
	}
	auto emitTri = [&](int i0, int i1, int i2) {
		float vp[3][3];
		const size_t base = compact ? frame.vertsCompact.size() : frame.verts.size();
		const bool valid[3] = {
			emitVertexCached(i0, vp[0]),
			emitVertexCached(i1, vp[1]),
			emitVertexCached(i2, vp[2]),
		};
		// Screen-space signed area from the emitted clip positions
		// (NDC x right, y down, same orientation as PSP screen).
		float area2 = 0.0f;
		bool allFrontW = true;
		bool anyFrontW = false;
		bool finite = true;
		float centroidNdc[2] = {0.0f, 0.0f};
		float centroidLinearDepth = 0.0f;
		{
			float ndc[3][2];
			for (int i = 0; i < 3; i++) {
				const float *clip = compact ? frame.vertsCompact[base + i].clip : frame.verts[base + i].clip;
				const float *normal = compact ? frame.vertsCompact[base + i].normal : frame.verts[base + i].normal;
				if (clip[3] <= 0.0f) {
					allFrontW = false;
				} else {
					anyFrontW = true;
				}
				for (int k = 0; k < 4; k++) {
					finite = finite && std::isfinite(clip[k]);
				}
				const float invW = clip[3] != 0.0f ? 1.0f / clip[3] : 0.0f;
				ndc[i][0] = clip[0] * invW;
				ndc[i][1] = clip[1] * invW;
				centroidNdc[0] += ndc[i][0] / 3.0f;
				centroidNdc[1] += ndc[i][1] / 3.0f;
				centroidLinearDepth += normal[3] / 3.0f;
			}
			area2 = (ndc[1][0] - ndc[0][0]) * (ndc[2][1] - ndc[0][1]) -
				(ndc[1][1] - ndc[0][1]) * (ndc[2][0] - ndc[0][0]);
		}
		if (!finite || !anyFrontW) {
			// Fully behind the camera (or garbage coords): the GE
			// clips these away; replaying them can only smear.
			// Triangles merely crossing the near plane are kept:
			// homogeneous clip coords let the GPU clip them
			// correctly, like the color pass.
			if (compact) {
				frame.vertsCompact.resize(base);
			} else {
				frame.verts.resize(base);
			}
			frame.behindTris++;
			return;
		}
		if (cullEnabled && allFrontW &&
				((cullMode == GE_CULL_CCW && area2 <= 0.0f) ||
				 (cullMode == GE_CULL_CW && area2 >= 0.0f))) {
			if (compact) {
				frame.vertsCompact.resize(base);
			} else {
				frame.verts.resize(base);
			}
			frame.culledTris++;
			return;
		}
		// No backdrop/sky reclassification here: true sky and
		// cubemap shells are already excluded at prim level above
		// (no depth write, through/clear mode, or a translucent
		// textured layer whose alpha test passes every texel), so
		// replay leaves the vec4(0) clear there
		// and sampler4/5/6 read 0. Distant depth-writing
		// geometry (the mountain ring around a village) is a
		// physical object and keeps its normal/material/vcolor,
		// however far or large its triangles are; an earlier
		// far+large triangle drop deleted the mountain (and,
		// at a lower threshold, far building roofs).
		// Area-weighted depth histogram for the auto range (see
		// emitVertex). Extremes excluded: sky/far verts at depth 1
		// and near-plane verts at 0 would pin the percentiles and
		// wash the depth view out.
		if (allFrontW && centroidNdc[0] >= -1.0f && centroidNdc[0] <= 1.0f &&
				centroidNdc[1] >= -1.0f && centroidNdc[1] <= 1.0f &&
				centroidLinearDepth > 0.001f && centroidLinearDepth < 0.999f) {
			const float weight = std::min(1.0f, std::fabs(area2) * 0.125f);
			const int bin = std::min(63, (int)(centroidLinearDepth * 64.0f));
			frame.depthHist[bin] += 1 + (uint32_t)(weight * 4095.0f);
		}
		if (!needNormal || (valid[0] && valid[1] && valid[2])) {
			return;
		}
		const float e1[3] = {vp[1][0] - vp[0][0], vp[1][1] - vp[0][1], vp[1][2] - vp[0][2]};
		const float e2[3] = {vp[2][0] - vp[0][0], vp[2][1] - vp[0][1], vp[2][2] - vp[0][2]};
		float n[3] = {
			e1[1] * e2[2] - e1[2] * e2[1],
			e1[2] * e2[0] - e1[0] * e2[2],
			e1[0] * e2[1] - e1[1] * e2[0],
		};
		const float len = std::sqrt(n[0] * n[0] + n[1] * n[1] + n[2] * n[2]);
		if (len <= 0.000001f) {
			return;  // Degenerate; keep the facing placeholder.
		}
		// Keep n unnormalized: its length is twice the triangle
		// area, which weights the smooth accumulation below.
		{
			// Orient toward the camera deterministically from the
			// screen winding. The previous sign came from the
			// SubmitPrim "clockwise" flag, which is only relative to
			// the cull mode of the first prim in a joined batch
			// (GPUCommonHW), so the same geometry flipped normal
			// sign between frames as batch grouping changed: large
			// ground areas alternated green/purple in motion.
			// cross(e1,e2) faces the camera (+Z view) exactly when
			// the view-space xy area is positive; screen area sign
			// relates through the viewport scale signs and the proj
			// xy determinant. For double-sided geometry the screen
			// area sign flips with the visible side, so this also
			// faces the camera from either side, and it only changes
			// when the triangle itself flips facing (then it is a
			// backface and culled above when culling is on).
			const float projDet = renderProj[0] * renderProj[5] - renderProj[4] * renderProj[1];
			float sign = (area2 >= 0.0f ? 1.0f : -1.0f) *
				(vpScaleX * vpScaleY >= 0.0f ? 1.0f : -1.0f) *
				(projDet >= 0.0f ? 1.0f : -1.0f);
			if (!allFrontW) {
				// Screen area is meaningless with a vertex behind
				// the camera; orient by the view-space centroid
				// instead (normal must point back toward camera).
				const float cx = (vp[0][0] + vp[1][0] + vp[2][0]) / 3.0f;
				const float cy = (vp[0][1] + vp[1][1] + vp[2][1]) / 3.0f;
				const float cz = (vp[0][2] + vp[1][2] + vp[2][2]) / 3.0f;
				sign = (n[0] * cx + n[1] * cy + n[2] * cz) > 0.0f ? -1.0f : 1.0f;
			}
			if (sign < 0.0f) {
				n[0] = -n[0];
				n[1] = -n[1];
				n[2] = -n[2];
			}
		}
		frame.faceNormalTris++;
		const int srcIdx[3] = {i0, i1, i2};
		for (int i = 0; i < 3; i++) {
			if (!valid[i]) {
				const int clamped = std::max((int)lowerBound, std::min((int)upperBound, srcIdx[i]));
				const int slot = clamped - lowerBound;
				auto &acc = smoothAccum[slot];
				if (acc[0] == 0.0f && acc[1] == 0.0f && acc[2] == 0.0f) {
					smoothTouched.push_back(slot);
				}
				acc[0] += n[0];
				acc[1] += n[1];
				acc[2] += n[2];
				smoothPatches.push_back({base + (size_t)i, slot});
			}
		}
	};

	AdvanceCaptureDraw draw;
	draw.start = (uint32_t)(compact ? frame.vertsCompact.size() : frame.verts.size());
	draw.framebufAddr = gstate.getFrameBufAddress() & 0x3FFFFFFF;
	draw.scissor[0] = gstate.getScissorX1();
	draw.scissor[1] = gstate.getScissorY1();
	draw.scissor[2] = gstate.getScissorX2();
	draw.scissor[3] = gstate.getScissorY2();
	draw.rtWidth = rtWidth;
	draw.rtHeight = rtHeight;
	draw.hasNormal = hasNormal;
	draw.alphaTexIndex = alphaTexIndex;
	draw.alphaClampS = gstate.isTexCoordClampedS();
	draw.alphaClampT = gstate.isTexCoordClampedT();

	auto srcIndex = [&](int i) {
		return (int)ReadIndex(inds, indexType, i);
	};
	if (prim == GE_PRIM_TRIANGLES) {
		for (int i = 0; i < triVerts; i += 3) {
			emitTri(srcIndex(i), srcIndex(i + 1), srcIndex(i + 2));
		}
	} else if (prim == GE_PRIM_TRIANGLE_STRIP) {
		for (int i = 2; i < vertexCount; i++) {
			// Keep winding consistent across the strip.
			if ((i & 1) == 0) {
				emitTri(srcIndex(i - 2), srcIndex(i - 1), srcIndex(i));
			} else {
				emitTri(srcIndex(i - 1), srcIndex(i - 2), srcIndex(i));
			}
		}
	} else {  // GE_PRIM_TRIANGLE_FAN
		for (int i = 2; i < vertexCount; i++) {
			emitTri(srcIndex(0), srcIndex(i - 1), srcIndex(i));
		}
	}
	// Backfaces were culled per-triangle in emitTri; replay itself
	// still draws with no culling, depth resolves the rest.

	// Apply smoothed face normals, then reset the accumulator.
	for (int slot : smoothTouched) {
		auto &acc = smoothAccum[slot];
		const float len = std::sqrt(acc[0] * acc[0] + acc[1] * acc[1] + acc[2] * acc[2]);
		if (len > 0.000001f) {
			acc[0] /= len;
			acc[1] /= len;
			acc[2] /= len;
		} else {
			acc = {0.0f, 0.0f, 1.0f};
		}
	}
	for (const SmoothPatch &patch : smoothPatches) {
		const auto &acc = smoothAccum[patch.srcSlot];
		float *dst = compact ? frame.vertsCompact[patch.vertPos].normal : frame.verts[patch.vertPos].normal;
		dst[0] = acc[0];
		dst[1] = acc[1];
		dst[2] = acc[2];
	}
	for (int slot : smoothTouched) {
		smoothAccum[slot] = {0.0f, 0.0f, 0.0f};
	}

	draw.count = (uint32_t)(compact ? frame.vertsCompact.size() : frame.verts.size()) - draw.start;
	if (draw.count > 0) {
		frame.draws.push_back(draw);
		frame.recordedDraws++;
	}
}

void AdvanceCaptureRecordPrim(const void *verts, const void *inds, GEPrimitiveType prim,
	int vertexCount, const VertexDecoder *dec, uint32_t vertTypeID, bool clockwise,
	bool extended) {
	if (!g_advanceCaptureEnabled.load()) {
		return;
	}
	// Serialize against AdvanceCaptureSetEnabled clearing the
	// recording from the render thread on a config change, and
	// against the flip swap. Uncontended in steady state: flip and
	// record are both CPU-thread, the snapshot copy is the only
	// render-thread holder and it is one memcpy per present.
	std::lock_guard<std::mutex> guard(g_presentedMutex);
	if (!g_advanceCaptureEnabled.load()) {
		return;
	}
	if (extended) {
		g_recordingFrame.extendedPrims++;
	}
	const uint64_t startTicks = time_now_fast_ticks();
	AdvanceCaptureRecordPrimImpl(verts, inds, prim, vertexCount, dec, vertTypeID, clockwise);
	g_recordingFrame.captureTicks += time_now_fast_ticks() - startTicks;
}
