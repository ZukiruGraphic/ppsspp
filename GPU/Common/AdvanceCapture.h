// Copyright (c) 2012- PPSSPP Project.
//
// This program is free software: you can redistribute it and/or modify
// it under the terms of the GNU General Public License as published by
// the Free Software Foundation, version 2.0 or later versions.
//
// Advance shaders phase 2b: capture eligible GE 3D draws (world/view/proj
// matrices, vertex normals, material) as they are submitted, so
// PresentationCommon can replay them into a G-buffer that follows the
// game's 3D world instead of reading the display framebuffer's depth.

#pragma once

#include <cstdint>
#include <memory>
#include <vector>

class VertexDecoder;
enum GEPrimitiveType : int8_t;

// One replay vertex, already transformed to clip space on the CPU.
// Layout matches the replay pipeline's input layout in PresentationCommon:
//   Position  = clip xyzw (xy in NDC * w, z = raw depth 0..1 * w)
//   Normal    = view-space normal (xyz) + linear view depth 0..1 (w)
//   Color0    = material albedo rgb + specular mask a
//   Color1    = vertex color rgba
//   TexCoord0 = uv (for future material/texture work)
struct AdvanceCaptureVertex {
	float clip[4];
	float normal[4];
	float material[4];
	float vertexColor[4];
	float uv[2];
};

// Compact replay vertex used when the enabled advance shaders only need
// depth and/or normal (the common test-shader case): 40 bytes instead of
// 72, so capture, upload and the Vulkan push-pool copy all shrink.
struct AdvanceCaptureVertexCompact {
	float clip[4];
	float normal[4];
	float uv[2];
};

// Which G-buffer passes the enabled advance shaders actually sample.
// Determined in PresentationCommon from the fragment sources
// (sampler3..6) with RequiresDepth/RequiresNormal as fallback.
enum AdvanceBufferNeeds : uint32_t {
	ADVANCE_NEED_DEPTH = 1 << 0,     // sampler3
	ADVANCE_NEED_NORMAL = 1 << 1,    // sampler4
	ADVANCE_NEED_MATERIAL = 1 << 2,  // sampler5
	ADVANCE_NEED_VCOLOR = 1 << 3,    // sampler6
	ADVANCE_NEED_UIMASK = 1 << 4,    // sampler7
	ADVANCE_NEED_ALL = 0x1F,
};

// Alpha-test mask for one texture, decoded on the CPU at capture time
// from PSP memory (level 0). passMask texels are 255 where the GE alpha
// test passes for that texel's texture alpha, 0 where it discards.
// Presentation packs these into an atlas and the replay shader discards
// on it, so alpha-tested foliage cards stop being opaque rectangles in
// the G-buffer. Keyed/deduped within a frame by texture + test state.
struct AdvanceAlphaTexture {
	uint64_t key = 0;
	int width = 0;
	int height = 0;
	std::vector<uint8_t> passMask;
};

struct AdvanceCaptureDraw {
	uint32_t start = 0;
	uint32_t count = 0;
	uint32_t framebufAddr = 0;
	int scissor[4] = {0, 0, 0, 0};  // PSP pixels, x1 y1 x2 y2 inclusive
	int rtWidth = 480;
	int rtHeight = 272;
	bool hasNormal = false;
	// Index into AdvanceCaptureFrame::alphaTextures, -1 = no alpha
	// discard (no texture alpha test, or not decodable), -2 = alpha
	// test NEVER (discard everything).
	int alphaTexIndex = -1;
	bool alphaClampS = false;
	bool alphaClampT = false;
};

struct AdvanceCaptureFrame {
	// Full verts when material/vertex-color passes are needed, compact
	// verts otherwise. Only one of the two is filled per frame.
	std::vector<AdvanceCaptureVertex> verts;
	std::vector<AdvanceCaptureVertexCompact> vertsCompact;
	std::vector<AdvanceCaptureDraw> draws;
	// UI/HUD draws (through-mode triangles/rectangles) recorded
	// separately for the ui_mask buffer (sampler7): 1 where UI
	// covers the pixel, 0 for 3D world and sky/background.
	// Compact verts, clip xy already in NDC, uv for alpha mask.
	std::vector<AdvanceCaptureVertexCompact> uiVerts;
	std::vector<AdvanceCaptureDraw> uiDraws;
	int uiRecordedDraws = 0;
	// Shared with the cross-frame alpha mask cache; not re-decoded
	// while the texture content sample is unchanged.
	std::vector<std::shared_ptr<const AdvanceAlphaTexture>> alphaTextures;
	float nearZ = 0.0f;
	float farZ = 0.0f;
	// Auto depth range in sampler3.r units (percentiles of captured
	// inside verts, temporally smoothed at flip). Games with a tight
	// far plane put almost the whole scene at .r 0.8..1, so a fixed
	// 0..1 depth view washes out white; test shaders normalize by
	// this range when their Near/Far sliders are at defaults.
	float depthAutoNear = 0.0f;
	float depthAutoFar = 1.0f;
	uint32_t depthHist[64] = {};
	int culledTris = 0;  // backfaces dropped by GE cull state at capture
	int extendedPrims = 0;  // prims captured via ExtendNonIndexedPrim (never reach SubmitPrim)
	int recordedDraws = 0;
	int skippedDraws = 0;
	int skippedThroughOrClear = 0;
	int skippedNoDepth = 0;
	int skippedBlended = 0;
	int skippedColorMask = 0;  // depth/stencil prepass draws (no color write)
	int behindTris = 0;  // triangles fully behind the camera / non-finite
	int insideVerts = 0;
	int noNormalVerts = 0;  // verts without a usable vertex normal (face normal filled in)
	int faceNormalTris = 0;
	int alphaDraws = 0;     // draws with a decoded alpha-test mask
	int alphaSkipped = 0;   // alpha-tested draws we could not decode a mask for
	int alphaCacheHits = 0;
	int alphaCacheMisses = 0;
	uint64_t captureTicks = 0;  // time_now_fast_ticks spent recording
	bool cameraHack = false;  // 3D camera hacks changed the render matrices this frame
	bool overflowed = false;
	uint64_t frameId = 0;  // flip counter value when this frame was snapshotted

	bool empty() const { return draws.empty() || (verts.empty() && vertsCompact.empty()); }
	size_t vertCount() const { return verts.size() + vertsCompact.size(); }
	bool compact() const { return !vertsCompact.empty(); }
	// Framebuffer address most recorded vertices targeted (the main 3D
	// render target, as opposed to render-to-texture passes).
	uint32_t DominantFramebufAddr() const;
	// Dominant target including render-target size: a shadow/reflection
	// pass can reuse the main framebuffer address at a different size,
	// and its geometry (normalized by that size) must not replay into
	// the main G-buffer.
	void DominantTarget(uint32_t *addr, int *rtWidth, int *rtHeight) const;
	bool HasNormals(uint32_t framebufAddr) const;
};

// Set by PresentationCommon when the post chain needs advance buffers.
// Recording is completely inert while disabled.
void AdvanceCaptureSetEnabled(bool enabled, uint32_t needs = ADVANCE_NEED_ALL);
bool AdvanceCaptureEnabled();
uint32_t AdvanceCaptureNeeds();

// Lightweight near/far tracking for the default presentation-depth
// mode (no geometry capture): the first depth-writing 3D prim of a
// GE frame snapshots the render projection's near/far, snapshotted
// again at flip like the capture. One bool check per prim, one
// matrix read per frame.
// GE light/material state snapshotted once per GE frame from the
// first depth-writing, color-writing 3D prim (the same prim that
// snapshots near/far), presented at flip like the capture. All
// positions/directions are view space, matching sampler4 normals:
// the GE itself lights in view space (lpos is already view-space,
// directional lpos is the normalized to-light direction).
struct AdvanceLightState {
	// xyz: view-space position (point/spot) or normalized
	// to-light direction (directional). w: GE light type
	// (0 directional, 1 point, 2 spot, 3 unknown).
	float lightPos[4][4] = {};
	// xyz: normalized to-light direction (directional/point) or
	// GE spot direction (spot). w: GE light computation
	// (0 diffuse only, 1 diffuse+specular, 2 powered diffuse).
	float lightDir[4][4] = {};
	float lightColor[4][4] = {};     // diffuse rgb, a = enabled 1/0
	float lightAmbient[4][4] = {};   // ambient rgb, a = enabled 1/0
	float lightSpecular[4][4] = {};  // specular rgb, a = enabled 1/0
	float ambientColor[4] = {};       // scene ambient rgb + alpha
	float materialAmbient[4] = {};    // rgb + material alpha
	float materialDiffuse[4] = {};    // rgb, a = 1
	float materialSpecular[4] = {};   // rgb, a = specular coefficient
	float materialEmissive[4] = {};   // rgb, a = 1
	// xyz: camera position in world space (inverse view
	// translation). w: lighting enabled 1/0. In view space the
	// camera is the origin, so view-space relighting needs no
	// camera uniform; this is for world-space math.
	float cameraPos[4] = {};
	// x: materialupdate bits (1 ambient, 2 diffuse, 4 specular
	// taken from vertex color), y: secondary color (lmode),
	// z: first prim carried vertex color 1/0, w: valid 1/0.
	float lightState[4] = {};
	// Exact projection coefficients (proj[0], proj[5], proj[8],
	// proj[9]) for view-position reconstruction: with dist =
	// near * pow(256, sampler3.r + sampler3.a/255) and
	// ndc = uv * 2 - 1, viewPos = vec3(dist * (ndc.x + z) / x,
	// dist * (ndc.y + w) / y, -dist). No nominal-FOV guess.
	// View space needs no view matrix (identity, camera at
	// origin); cameraPos above covers world-space math.
	float projParams[4] = {};
};
bool AdvanceGetLightState(AdvanceLightState *out);

void AdvanceSetDepthTracking(bool enabled);
bool AdvanceDepthTrackingEnabled();
void AdvanceNoteDepthPrim(uint32_t vertTypeID = 0);
bool AdvanceGetTrackedNearFar(float *nearZ, float *farZ);

// Called at presentation BeginFrame (every host frame/vblank). Does
// NOT clear the recording: a 30fps game renders one GE frame across
// two vblanks, and clearing per vblank presented half-geometry
// buffers alternating with the other half (flicker in motion).
void AdvanceCaptureBeginFrame();

// Called on actual display flip: snapshots the recording as the
// presented frame (the geometry that produced the displayed color
// frame) and starts a fresh recording for the next GE frame.
// Duplicate presents between flips reuse the snapshot.
void AdvanceCaptureFlip();

// Called from DrawEngineCommon::SubmitPrim for every submitted prim.
// Classification (through/clear/blended/HUD-ish) happens inside.
void AdvanceCaptureRecordPrim(const void *verts, const void *inds, GEPrimitiveType prim,
	int vertexCount, const VertexDecoder *dec, uint32_t vertTypeID, bool clockwise,
	bool extended = false);

// Threading: capture recording and AdvanceCaptureFlip run on the CPU
// thread; presentation replay runs on the render thread. The presented
// snapshot must therefore be copied out under a lock, never read by
// reference: the next flip swaps and clears the very vectors a replay
// in progress is iterating, which tore the normal buffer into
// partial/empty purple frames in motion. At the pre-optimization 2fps
// the threads effectively serialized and this never showed; making
// capture cheap let the CPU run ahead into the replay.
AdvanceCaptureFrame AdvanceCaptureSnapshot();
uint64_t AdvanceCapturePresentedFrameId();
// Near/far + auto range of the presented snapshot, for uniforms.
void AdvanceCapturePresentedDepthParams(float *nearZ, float *farZ, float *autoNear, float *autoFar);
