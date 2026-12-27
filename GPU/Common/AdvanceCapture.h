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
	float pad[2];
};

struct AdvanceCaptureDraw {
	uint32_t start = 0;
	uint32_t count = 0;
	uint32_t framebufAddr = 0;
	int scissor[4] = {0, 0, 0, 0};  // PSP pixels, x1 y1 x2 y2 inclusive
	int rtWidth = 480;
	int rtHeight = 272;
	bool hasNormal = false;
};

struct AdvanceCaptureFrame {
	std::vector<AdvanceCaptureVertex> verts;
	std::vector<AdvanceCaptureDraw> draws;
	float nearZ = 0.0f;
	float farZ = 0.0f;
	int recordedDraws = 0;
	int skippedDraws = 0;
	int skippedThroughOrClear = 0;
	int skippedNoDepth = 0;
	int skippedBlended = 0;
	int insideVerts = 0;
	int noNormalVerts = 0;  // verts without a usable vertex normal (face normal filled in)
	int faceNormalTris = 0;
	bool cameraHack = false;  // 3D camera hacks changed the render matrices this frame
	bool overflowed = false;

	bool empty() const { return draws.empty() || verts.empty(); }
	// Framebuffer address most recorded vertices targeted (the main 3D
	// render target, as opposed to render-to-texture passes).
	uint32_t DominantFramebufAddr() const;
	bool HasNormals(uint32_t framebufAddr) const;
};

// Set by PresentationCommon when the post chain needs advance buffers.
// Recording is completely inert while disabled.
void AdvanceCaptureSetEnabled(bool enabled);
bool AdvanceCaptureEnabled();

// Called at presentation BeginFrame: starts a fresh capture.
void AdvanceCaptureBeginFrame();

// Called from DrawEngineCommon::SubmitPrim for every submitted prim.
// Classification (through/clear/blended/HUD-ish) happens inside.
void AdvanceCaptureRecordPrim(const void *verts, const void *inds, GEPrimitiveType prim,
	int vertexCount, const VertexDecoder *dec, uint32_t vertTypeID, bool clockwise);

const AdvanceCaptureFrame &AdvanceCaptureGetFrame();
