// Copyright (c) 2012- PPSSPP Project.
//
// This program is free software: you can redistribute it and/or modify
// it under the terms of the GNU General Public License as published by
// the Free Software Foundation, version 2.0 or later versions.

#include <algorithm>
#include <cmath>
#include <cstring>

#include "Common/Log.h"
#include "GPU/ge_constants.h"
#include "GPU/GPUState.h"
#include "GPU/GPUStateSIMDUtil.h"
#include "GPU/Common/AdvanceCapture.h"
#include "GPU/Common/VertexDecoderCommon.h"
#include "GPU/Common/VertexReader.h"

static bool g_advanceCaptureEnabled = false;
static AdvanceCaptureFrame g_advanceCaptureFrame;

// Expanded triangle vertices per frame. A busy PSP scene is well under
// this; the cap only guards against pathological accumulation when
// presentation doesn't run for several frames.
// 262k verts * 72 bytes = ~19MB replay buffer. The Vulkan thin3d Draw
// copies the whole bound buffer into the push pool on every draw call,
// so replay cost scales with buffer size; keep this modest.
static constexpr size_t MAX_CAPTURE_VERTS = 262144;

void AdvanceCaptureSetEnabled(bool enabled) {
	if (enabled != g_advanceCaptureEnabled) {
		INFO_LOG(Log::FrameBuf, "AdvanceCapture %s", enabled ? "enabled" : "disabled");
	}
	g_advanceCaptureEnabled = enabled;
	if (!enabled) {
		g_advanceCaptureFrame = AdvanceCaptureFrame();
	}
}

bool AdvanceCaptureEnabled() {
	return g_advanceCaptureEnabled;
}

void AdvanceCaptureBeginFrame() {
	g_advanceCaptureFrame = AdvanceCaptureFrame();
}

const AdvanceCaptureFrame &AdvanceCaptureGetFrame() {
	return g_advanceCaptureFrame;
}

uint32_t AdvanceCaptureFrame::DominantFramebufAddr() const {
	// Few distinct targets per frame; a small linear tally is fine.
	uint32_t addrs[16] = {};
	uint32_t counts[16] = {};
	int numAddrs = 0;
	for (const auto &draw : draws) {
		int i = 0;
		for (; i < numAddrs; i++) {
			if (addrs[i] == draw.framebufAddr) {
				break;
			}
		}
		if (i == numAddrs) {
			if (numAddrs >= 16) {
				continue;
			}
			addrs[numAddrs++] = draw.framebufAddr;
		}
		counts[i] += draw.count;
	}
	uint32_t bestAddr = 0;
	uint32_t bestCount = 0;
	for (int i = 0; i < numAddrs; i++) {
		if (counts[i] > bestCount) {
			bestCount = counts[i];
			bestAddr = addrs[i];
		}
	}
	return bestAddr;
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
static bool ProjNearFar(const float proj[16], float *nearZ, float *farZ) {
	const float a = proj[10];
	const float b = proj[14];
	const float c = proj[11];
	if (std::fabs(c + 1.0f) > 0.01f || std::fabs(a - 1.0f) < 0.0001f || std::fabs(a + 1.0f) < 0.0001f) {
		return false;
	}
	const float n = b / (a - 1.0f);
	const float f = b / (a + 1.0f);
	if (!(n > 0.0f) || !(f > n) || !std::isfinite(n) || !std::isfinite(f)) {
		return false;
	}
	*nearZ = n;
	*farZ = f;
	return true;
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

void AdvanceCaptureRecordPrim(const void *verts, const void *inds, GEPrimitiveType prim,
	int vertexCount, const VertexDecoder *dec, uint32_t vertTypeID, bool clockwise) {
	if (!g_advanceCaptureEnabled || !dec || vertexCount <= 0) {
		return;
	}
	AdvanceCaptureFrame &frame = g_advanceCaptureFrame;

	// Classification: only opaque-ish 3D triangles enter the G-buffer.
	// Through-mode is 2D/HUD, clear mode is clears, rectangles are
	// sprites/blits. Draws with neither depth test nor depth write are
	// overlays. Blended draws are skipped when their alpha can actually
	// be below 1 (material/vertex/texture alpha); fully opaque blended
	// draws (common for foliage with alpha test) are kept.
	const bool isTrianglePrim = prim == GE_PRIM_TRIANGLES || prim == GE_PRIM_TRIANGLE_STRIP || prim == GE_PRIM_TRIANGLE_FAN;
	if (!isTrianglePrim || gstate.isModeThrough() || gstate.isModeClear()) {
		frame.skippedDraws++;
		frame.skippedThroughOrClear++;
		return;
	}
	if (!gstate.isDepthTestEnabled() && !gstate.isDepthWriteEnabled()) {
		frame.skippedDraws++;
		frame.skippedNoDepth++;
		return;
	}
	const bool hasVertexColor = (vertTypeID & GE_VTYPE_COL_MASK) != GE_VTYPE_COL_NONE;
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
	if (frame.verts.size() + (size_t)triVerts > MAX_CAPTURE_VERTS) {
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
	std::vector<u8> decoded((size_t)decodeCount * stride + 64);
	const UVScale uvScale = LoadUVScaleOffset(gstate);
	dec->DecodeVerts(decoded.data(), (const u8 *)verts + (size_t)lowerBound * dec->VertexSize(), &uvScale, decodeCount);
	VertexReader reader(decoded.data(), dec->GetDecVtxFmt(), (int)vertTypeID);
	const bool hasNormal = reader.hasNormal();
	const bool hasUV = reader.hasUV();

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
		const float rawDepth = Clamp01(clip[2] * recipW * 0.5f + 0.5f);

		// View-space distance: camera looks down -Z in GE view space
		// for standard projections (proj[11] == -1).
		const float viewDist = p[11] < 0.0f ? -view[2] : view[2];
		float linearDepth;
		if (hasNearFar) {
			linearDepth = Clamp01((viewDist - nearZ) / (farZ - nearZ));
		} else {
			// No usable near/far (orthographic/custom proj): fall back
			// to raw depth so the buffer still shows structure.
			linearDepth = rawDepth;
		}

		float viewNormal[3] = {0.0f, 0.0f, 1.0f};
		bool validNormal = false;
		if (hasNormal) {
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
		if (!validNormal) {
			frame.noNormalVerts++;
		}

		float color[4] = {1.0f, 1.0f, 1.0f, 1.0f};
		if (hasVertexColor) {
			reader.ReadColor0(color);
		}
		float uv[2] = {0.0f, 0.0f};
		if (hasUV) {
			reader.ReadUV(uv);
		}

		AdvanceCaptureVertex v{};
		v.clip[0] = ndcX * w;
		v.clip[1] = ndcY * w;
		v.clip[2] = rawDepth * w;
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
		}
		frame.verts.push_back(v);
		return validNormal;
	};

	// Emit one triangle, filling any missing vertex normals with the
	// geometric face normal (view space, oriented toward the camera).
	// Smooth entity normals are kept untouched.
	auto emitTri = [&](int i0, int i1, int i2) {
		float vp[3][3];
		const size_t base = frame.verts.size();
		const bool valid[3] = {
			emitVertex(i0, vp[0]),
			emitVertex(i1, vp[1]),
			emitVertex(i2, vp[2]),
		};
		if (valid[0] && valid[1] && valid[2]) {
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
		n[0] /= len;
		n[1] /= len;
		n[2] /= len;
		// Camera sits at the view-space origin: flip so the normal
		// faces it, regardless of the game's winding convention.
		const float centroid[3] = {
			(vp[0][0] + vp[1][0] + vp[2][0]) / 3.0f,
			(vp[0][1] + vp[1][1] + vp[2][1]) / 3.0f,
			(vp[0][2] + vp[1][2] + vp[2][2]) / 3.0f,
		};
		if (n[0] * centroid[0] + n[1] * centroid[1] + n[2] * centroid[2] > 0.0f) {
			n[0] = -n[0];
			n[1] = -n[1];
			n[2] = -n[2];
		}
		frame.faceNormalTris++;
		for (int i = 0; i < 3; i++) {
			if (!valid[i]) {
				frame.verts[base + i].normal[0] = n[0];
				frame.verts[base + i].normal[1] = n[1];
				frame.verts[base + i].normal[2] = n[2];
			}
		}
	};

	AdvanceCaptureDraw draw;
	draw.start = (uint32_t)frame.verts.size();
	draw.framebufAddr = gstate.getFrameBufAddress() & 0x3FFFFFFF;
	draw.scissor[0] = gstate.getScissorX1();
	draw.scissor[1] = gstate.getScissorY1();
	draw.scissor[2] = gstate.getScissorX2();
	draw.scissor[3] = gstate.getScissorY2();
	draw.rtWidth = rtWidth;
	draw.rtHeight = rtHeight;
	draw.hasNormal = hasNormal;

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
	(void)clockwise;  // Replay does not cull; depth resolves visibility.

	draw.count = (uint32_t)frame.verts.size() - draw.start;
	if (draw.count > 0) {
		frame.draws.push_back(draw);
		frame.recordedDraws++;
	}
}
