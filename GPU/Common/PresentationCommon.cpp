// Copyright (c) 2012- PPSSPP Project.

// This program is free software: you can redistribute it and/or modify
// it under the terms of the GNU General Public License as published by
// the Free Software Foundation, version 2.0 or later versions.

// This program is distributed in the hope that it will be useful,
// but WITHOUT ANY WARRANTY; without even the implied warranty of
// MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
// GNU General Public License 2.0 for more details.

// A copy of the GPL 2.0 should have been included with the program.
// If not, see http://www.gnu.org/licenses/

// Official git repository and contact information can be found at
// https://github.com/hrydgard/ppsspp and http://www.ppsspp.org/.

#include <algorithm>
#include <cmath>
#include <set>
#include <cstdint>
#include <cstring>
#include <memory>

#include "ppsspp_config.h"
#include "Common/GPU/thin3d.h"
#include "Common/GPU/ShaderWriter.h"

#include "Common/System/Display.h"
#include "Common/System/System.h"
#include "Common/System/OSD.h"
#include "Common/File/VFS/VFS.h"
#include "Common/VR/PPSSPPVR.h"
#ifdef __LIBRETRO__
#include "libretro/LibretroVR.h"
#endif
#include "Common/Math/geom2d.h"
#include "Common/Log.h"
#include "Common/TimeUtil.h"
#include "Core/Config.h"
#include "Core/ConfigValues.h"
#include "Core/System.h"
#include "Core/HW/Display.h"
#include "GPU/Common/Overlay.h"
#include "GPU/Common/PostShader.h"
#include "GPU/Common/PresentationCommon.h"
#include "GPU/GPUState.h"
#include "Common/GPU/ShaderTranslation.h"

struct Vertex {
	float x, y, z;
	float u, v;
	uint32_t rgba;
};

static bool g_overrideScreenBounds;
static Bounds g_screenBounds;

void SetOverrideScreenFrame(const Bounds *bounds) {
	g_overrideScreenBounds = bounds != nullptr;
	if (bounds) {
		g_screenBounds = *bounds;
	}
}

OutputParams PrimaryOutputParams(int pixelWidth, int pixelHeight) {
	OutputParams output;
	output.pixelWidth = pixelWidth;
	output.pixelHeight = pixelHeight;
	// Remove the DPI scale to get back to pixels.
	output.insetLeft = System_GetPropertyFloat(SYSPROP_DISPLAY_SAFE_INSET_LEFT) / g_display.dpi_scale_x;
	output.insetRight = System_GetPropertyFloat(SYSPROP_DISPLAY_SAFE_INSET_RIGHT) / g_display.dpi_scale_x;
	output.insetTop = System_GetPropertyFloat(SYSPROP_DISPLAY_SAFE_INSET_TOP) / g_display.dpi_scale_y;
	output.insetBottom = System_GetPropertyFloat(SYSPROP_DISPLAY_SAFE_INSET_BOTTOM) / g_display.dpi_scale_y;
	output.orientation = g_display.GetDeviceOrientation();
	output.rotation = g_display.rotation;
	output.rotMatrix = g_display.rot_matrix;
	output.useOverrideFrame = true;
	return output;
}

FRect GetScreenFrame(bool ignoreScreenInsets, const OutputParams &output) {
	FRect rc = FRect{
		0.0f,
		0.0f,
		(float)output.pixelWidth,
		(float)output.pixelHeight,
	};

	const bool applyInset = !ignoreScreenInsets;

	if (g_overrideScreenBounds && output.useOverrideFrame) {
		// Set rectangle to match central node. Here we ignore bIgnoreScreenInsets.
		rc.x = g_screenBounds.x;
		rc.y = g_screenBounds.y;
		rc.w = g_screenBounds.w;
		rc.h = g_screenBounds.h;
	} else if (applyInset) {
		float left = output.insetLeft;
		float right = output.insetRight;
		float top = output.insetTop;
		float bottom = output.insetBottom;

		// NOTE: Similarly to what we do in UI, we disregard any bottom inset when in landscape mode.
		if (output.orientation == DeviceOrientation::Landscape) {
			bottom = 0.0f;
		}

		// Adjust left edge to compensate for cutouts (notches) if any.
		rc.x += left;
		rc.w -= (left + right);
		rc.y += top;
		rc.h -= (top + bottom);
	}

	return rc;
}

FRect GetScreenFrame(bool ignoreScreenInsets, float pixelWidth, float pixelHeight) {
	return GetScreenFrame(ignoreScreenInsets, PrimaryOutputParams((int)pixelWidth, (int)pixelHeight));
}

void CalculateDisplayOutputRect(const DisplayLayoutConfig &config, FRect *rc, float origW, float origH, const FRect &screenFrame, int rotation) {
	CalculateDisplayOutputRect(config, rc, origW, origH, screenFrame, rotation, g_display.GetDeviceOrientation());
}

void CalculateDisplayOutputRect(const DisplayLayoutConfig &config, FRect *rc, float origW, float origH, const FRect &screenFrame, int rotation, DeviceOrientation outputOrientation) {
	float outW;
	float outH;

	bool rotated = rotation == ROTATION_LOCKED_VERTICAL || rotation == ROTATION_LOCKED_VERTICAL180;

	bool stretch = config.bDisplayStretch && !config.bDisplayIntegerScale;

	float offsetX = config.fDisplayOffsetX;
	float offsetY = config.fDisplayOffsetY;

	float scale = config.fDisplayScale;

	// With an overlay that has a hole, the game is fit into the hole instead. The offset and scale
	// options were already applied to the overlay itself, see GetOverlayLayout.
	FRect frame = screenFrame;
	OverlayLayout overlay;
	const bool inOverlayHole = GetOverlayLayout(config, screenFrame.x, screenFrame.y, screenFrame.w, screenFrame.h, &overlay) && overlay.hasHole;
	if (inOverlayHole) {
		frame = FRect{ overlay.holeX, overlay.holeY, overlay.holeW, overlay.holeH };
		offsetX = 0.5f;
		offsetY = 0.5f;
		scale = 1.0f;
	}
	float aspectRatioAdjust = config.fDisplayAspectRatio;

	float origRatio = !rotated ? origW / origH : origH / origW;
	float frameRatio = frame.w / frame.h;

	if (stretch) {
		// Automatically set aspect ratio to match the display, IF the rotation matches the output display ratio! Otherwise, just
		// ignore it because actually stretching will just look silly.
		if (rotated == (outputOrientation == DeviceOrientation::Portrait)) {
			origRatio = frameRatio;
		} else {
			origRatio *= aspectRatioAdjust;
		}
	} else {
		origRatio *= aspectRatioAdjust;
	}

	float scaledWidth = frame.w * scale;
	float scaledHeight = frame.h * scale;

	if (origRatio > frameRatio) {
		// Image is wider than frame. Center vertically.
		outW = scaledWidth;
		outH = scaledWidth / origRatio;
	} else {
		// Image is taller than frame. Center horizontally.
		outW = scaledHeight * origRatio;
		outH = scaledHeight;
	}

	// Ye olde 1080p hack: If everything is setup to exactly cover the screen (defaults), and the screen display aspect ratio is 16:9,
	// cut off one line from the top and bottom.
	if (!inOverlayHole && scale == 1.0f && aspectRatioAdjust == 1.0f && offsetX == 0.5f && offsetY == 0.5f && g_Config.bDisplayCropTo16x9) {
		if (fabsf(frame.w / frame.h - 16.0f / 9.0f) < 0.0001f) {
			outW *= 272.0f / 270.0f;
			outH *= 272.0f / 270.0f;
		}
	}

	if (config.bDisplayIntegerScale) {
		float wDim = 480.0f;
		if (rotated) {
			wDim = 272.0f;
		}

		int zoom = g_Config.iInternalResolution;
		if (zoom == 0) {
			// Auto (1:1) mode, not super meaningful with integer scaling, but let's do something that makes
			// some sense. use the longest dimension, just to have something. round down.
			if (!config.InternalRotationIsPortrait()) {
				zoom = (PSP_CoreParameter().pixelWidth) / 480;
			} else {
				zoom = (PSP_CoreParameter().pixelHeight) / 480;
			}
		}
		// If integer scaling, limit ourselves to even multiples of the rendered resolution,
		// to make sure all the pixels are square.
		wDim *= zoom;
		outW = std::max(1.0f, floorf(outW / wDim)) * wDim;
		outH = outW / origRatio;
	}

	if (IsVREnabled()) {
		rc->x = 0;
		rc->y = 0;
		rc->w = floorf(frame.w);
		rc->h = floorf(frame.h);
		outW = frame.w;
		outH = frame.h;
	} else if (inOverlayHole && overlay.layer == OverlayLayer::Foreground) {
		// Round outwards, so no black seam shows between the game and the overlay's border.
		const float x0 = frame.x + frame.w * offsetX - outW * 0.5f;
		const float y0 = frame.y + frame.h * offsetY - outH * 0.5f;
		rc->x = floorf(x0);
		rc->y = floorf(y0);
		rc->w = ceilf(x0 + outW) - rc->x;
		rc->h = ceilf(y0 + outH) - rc->y;
	} else {
		rc->x = floorf(frame.x + frame.w * offsetX - outW * 0.5f);
		rc->y = floorf(frame.y + frame.h * offsetY - outH * 0.5f);
		rc->w = floorf(outW);
		rc->h = floorf(outH);
	}
}

PresentationCommon::PresentationCommon(Draw::DrawContext *draw) : draw_(draw) {
	CreateDeviceObjects();
}

PresentationCommon::~PresentationCommon() {
	DestroyDeviceObjects();
}

// Cardboard VR is for the device's own screen, in a headset, not a TV.
bool PresentationCommon::UseCardboard(const DisplayLayoutConfig &config) const {
	return config.bEnableCardboardVR && !hasOutputOverride_;
}

void PresentationCommon::GetCardboardSettings(const DisplayLayoutConfig &config, const OutputParams &output, CardboardSettings *cardboardSettings) const {
	if (!UseCardboard(config)) {
		cardboardSettings->enabled = false;
		return;
	}

	// Calculate Cardboard Settings
	float cardboardScreenScale = config.iCardboardScreenSize / 100.0f;
	float cardboardScreenWidth = output.pixelWidth / 2.0f * cardboardScreenScale;
	float cardboardScreenHeight = output.pixelHeight * cardboardScreenScale;
	float cardboardMaxXShift = (output.pixelWidth / 2.0f - cardboardScreenWidth) / 2.0f;
	float cardboardUserXShift = config.iCardboardXShift / 100.0f * cardboardMaxXShift;
	float cardboardLeftEyeX = cardboardMaxXShift + cardboardUserXShift;
	float cardboardRightEyeX = output.pixelWidth / 2.0f + cardboardMaxXShift - cardboardUserXShift;
	float cardboardMaxYShift = output.pixelHeight / 2.0f - cardboardScreenHeight / 2.0f;
	float cardboardUserYShift = config.iCardboardYShift / 100.0f * cardboardMaxYShift;
	float cardboardScreenY = cardboardMaxYShift + cardboardUserYShift;

	cardboardSettings->enabled = true;
	cardboardSettings->leftEyeXPosition = cardboardLeftEyeX;
	cardboardSettings->rightEyeXPosition = cardboardRightEyeX;
	cardboardSettings->screenYPosition = cardboardScreenY;
	cardboardSettings->screenWidth = cardboardScreenWidth;
	cardboardSettings->screenHeight = cardboardScreenHeight;
}

static float GetShaderSettingValue(const ShaderInfo *shaderInfo, int i, const char *nameSuffix) {
	std::string key = shaderInfo->section + nameSuffix;
	auto it = g_Config.mPostShaderSetting.find(key);
	if (it != g_Config.mPostShaderSetting.end())
		return it->second;
	return shaderInfo->settings[i].value;
}

void PresentationCommon::CalculatePostShaderUniforms(int bufferWidth, int bufferHeight, int targetWidth, int targetHeight, const ShaderInfo *shaderInfo, PostShaderUniforms *uniforms) const {
	float u_delta = 1.0f / bufferWidth;
	float v_delta = 1.0f / bufferHeight;
	float u_pixel_delta = 1.0f / targetWidth;
	float v_pixel_delta = 1.0f / targetHeight;
	int flipCount = __DisplayGetFlipCount();
	int vCount = __DisplayGetVCount();
	float time[4] = { (float)time_now_d(), (vCount % 60) * 1.0f / 60.0f, (float)vCount, (float)(flipCount % 60) };

	uniforms->texelDelta[0] = u_delta;
	uniforms->texelDelta[1] = v_delta;
	uniforms->pixelDelta[0] = u_pixel_delta;
	uniforms->pixelDelta[1] = v_pixel_delta;
	memcpy(uniforms->time, time, 4 * sizeof(float));
	uniforms->timeDelta[0] = time[0] - previousUniforms_.time[0];
	uniforms->timeDelta[1] = (time[2] - previousUniforms_.time[2]) * (1.0f / 60.0f);
	uniforms->timeDelta[2] = time[2] - previousUniforms_.time[2];
	uniforms->timeDelta[3] = time[3] != previousUniforms_.time[3] ? 1.0f : 0.0f;
	uniforms->video = hasVideo_ ? 1.0f : 0.0f;
	uniforms->vr = IsVREnabled() && IsBigScreenVRMode() ? 1.0f : 0.0f;

	// The shader translator tacks this onto our shaders, if we don't set it they render garbage.
	uniforms->gl_HalfPixel[0] = u_pixel_delta * 0.5f;
	uniforms->gl_HalfPixel[1] = v_pixel_delta * 0.5f;

	uniforms->setting[0] = GetShaderSettingValue(shaderInfo, 0, "SettingCurrentValue1");
	uniforms->setting[1] = GetShaderSettingValue(shaderInfo, 1, "SettingCurrentValue2");
	uniforms->setting[2] = GetShaderSettingValue(shaderInfo, 2, "SettingCurrentValue3");
	uniforms->setting[3] = GetShaderSettingValue(shaderInfo, 3, "SettingCurrentValue4");
	uniforms->setting2[0] = GetShaderSettingValue(shaderInfo, 4, "SettingCurrentValue5");
	uniforms->setting2[1] = GetShaderSettingValue(shaderInfo, 5, "SettingCurrentValue6");
	uniforms->setting2[2] = GetShaderSettingValue(shaderInfo, 6, "SettingCurrentValue7");
	uniforms->setting2[3] = GetShaderSettingValue(shaderInfo, 7, "SettingCurrentValue8");

	// Advance shaders: near/far are the game's actual projection
	// near/far, from GE capture in capture mode or from the
	// lightweight per-frame tracking in presentation-depth mode.
	// Only when neither has seen a 3D prim yet does linearization
	// fall back to an assumed ratio of 100.
	float capNear = 0.0f, capFar = 0.0f, capAutoNear = 0.0f, capAutoFar = 1.0f;
	AdvanceCapturePresentedDepthParams(&capNear, &capFar, &capAutoNear, &capAutoFar);
	float trackedNear = 0.0f, trackedFar = 0.0f;
	// Only forced capture-depth mode reports capture near/far and
	// the auto range; hybrid mode's depth is presentation depth
	// and keeps the tracked near/far + (0,1) auto range exactly.
	if (advanceCaptureMode_ && advanceGBufferValid_ && capNear > 0.0f && capFar > capNear) {
		uniforms->depthParams[0] = capNear;
		uniforms->depthParams[1] = capFar;
		// Auto depth range in sampler3.r units (see AdvanceCapture):
		// shaders can normalize by this instead of fixed 0..1 when
		// the game's far plane compresses the scene near 1.
		uniforms->depthParams[2] = capAutoNear;
		uniforms->depthParams[3] = capAutoFar;
	} else if (AdvanceGetTrackedNearFar(&trackedNear, &trackedFar)) {
		uniforms->depthParams[0] = trackedNear;
		uniforms->depthParams[1] = trackedFar;
		uniforms->depthParams[2] = 0.0f;  // no auto range without capture
		uniforms->depthParams[3] = 1.0f;
	} else {
		uniforms->depthParams[0] = 1.0f;    // assumed near
		uniforms->depthParams[1] = 256.0f;  // assumed far (log range)
		uniforms->depthParams[2] = 0.0f;    // auto range: full
		uniforms->depthParams[3] = 1.0f;
	}

	// Advance shaders: GE sun/lights + material, snapshotted per
	// frame (AdvanceCapture). Zeroed (all lights disabled) until
	// the first 3D prim is seen.
	AdvanceLightState lights;
	if (AdvanceGetLightState(&lights)) {
		memcpy(uniforms->lightPos, lights.lightPos, sizeof(uniforms->lightPos));
		memcpy(uniforms->lightDir, lights.lightDir, sizeof(uniforms->lightDir));
		memcpy(uniforms->lightColor, lights.lightColor, sizeof(uniforms->lightColor));
		memcpy(uniforms->lightAmbient, lights.lightAmbient, sizeof(uniforms->lightAmbient));
		memcpy(uniforms->lightSpecular, lights.lightSpecular, sizeof(uniforms->lightSpecular));
		memcpy(uniforms->ambientColor, lights.ambientColor, sizeof(uniforms->ambientColor));
		memcpy(uniforms->materialAmbient, lights.materialAmbient, sizeof(uniforms->materialAmbient));
		memcpy(uniforms->materialDiffuse, lights.materialDiffuse, sizeof(uniforms->materialDiffuse));
		memcpy(uniforms->materialSpecular, lights.materialSpecular, sizeof(uniforms->materialSpecular));
		memcpy(uniforms->materialEmissive, lights.materialEmissive, sizeof(uniforms->materialEmissive));
		memcpy(uniforms->cameraPos, lights.cameraPos, sizeof(uniforms->cameraPos));
		memcpy(uniforms->lightState, lights.lightState, sizeof(uniforms->lightState));
		memcpy(uniforms->projParams, lights.projParams, sizeof(uniforms->projParams));
	} else {
		memset(uniforms->lightPos, 0, sizeof(PostShaderUniforms) - offsetof(PostShaderUniforms, lightPos));
	}
}

static std::string ReadShaderSrc(const Path &filename) {
	size_t sz = 0;
	char *data = (char *)g_VFS.ReadFile(filename.c_str(), &sz);
	if (!data) {
		return "";
	}

	std::string src(data, sz);
	delete[] data;
	return src;
}

// Note: called on resize and settings changes.
// Also takes care of making sure the appropriate stereo shader is compiled.
bool PresentationCommon::UpdatePostShader(const DisplayLayoutConfig &config) {
	DestroyStereoShader();

	const bool useStereo = gstate_c.Use(GPU_USE_SIMPLE_STEREO_PERSPECTIVE);
	// Before looking up any of them. Nothing else may have loaded the list yet (starting a game directly, say).
	if (useStereo || !g_Config.vPostShaderNames.empty()) {
		ReloadAllPostShaderInfo(draw_);
	}

	if (useStereo) {
		const ShaderInfo *stereoShaderInfo = GetPostShaderInfo(g_Config.sStereoToMonoShader);
		if (stereoShaderInfo) {
			bool result = CompilePostShader(stereoShaderInfo, &stereoPipeline_);
			if (result) {
				stereoShaderInfo_ = new ShaderInfo(*stereoShaderInfo);
			}
		} else {
			WARN_LOG(Log::G3D, "Failed to get info about stereo shader '%s'", g_Config.sStereoToMonoShader.c_str());
		}
	}

	std::vector<const ShaderInfo *> shaderInfo;
	if (!g_Config.vPostShaderNames.empty()) {
		shaderInfo = GetFullPostShadersChain(g_Config.vPostShaderNames);
	}

	DestroyPostShader();
	if (shaderInfo.empty()) {
		usePostShader_ = false;
		return false;
	}

	bool usePreviousFrame = false;
	bool usePreviousAtOutputResolution = false;
	for (size_t i = 0; i < shaderInfo.size(); ++i) {
		const ShaderInfo *next = i + 1 < shaderInfo.size() ? shaderInfo[i + 1] : nullptr;
		Draw::Pipeline *postPipeline = nullptr;
		if (!BuildPostShader(config, shaderInfo[i], next, &postPipeline)) {
			DestroyPostShader();
			return false;
		}
		_dbg_assert_(postPipeline);
		postShaderPipelines_.push_back(postPipeline);
		postShaderInfo_.push_back(*shaderInfo[i]);
		if (shaderInfo[i]->usePreviousFrame) {
			usePreviousFrame = true;
			usePreviousAtOutputResolution = shaderInfo[i]->outputResolution;
		}
	}

	if (usePreviousFrame) {
		const OutputParams output = GetOutput();
		int w = usePreviousAtOutputResolution ? output.pixelWidth : renderWidth_;
		int h = usePreviousAtOutputResolution ? output.pixelHeight : renderHeight_;

		_dbg_assert_(w > 0 && h > 0);

		static constexpr int FRAMES = 2;
		previousFramebuffers_.resize(FRAMES);
		previousIndex_ = 0;

		for (int i = 0; i < FRAMES; ++i) {
			previousFramebuffers_[i] = draw_->CreateFramebuffer({ w, h, 1, 1, 0, false, "inter_presentation" });
			if (!previousFramebuffers_[i]) {
				DestroyPostShader();
				return false;
			}
		}
	}

	advanceBuffersNeeded_ = false;
	advanceNeeds_ = 0;
	advanceBufferScale_ = std::max(0.25f, std::min(1.0f, config.fAdvanceBufferScale));
	for (const auto &info : postShaderInfo_) {
		if (!ShaderNeedsAdvanceBuffers(&info)) {
			continue;
		}
		advanceBuffersNeeded_ = true;
		// Only replay the passes the chain actually samples. Parse the
		// fragment source for sampler3..6 (word-boundary match);
		// RequiresDepth/RequiresNormal union in, and a shader that
		// declares none of them conservatively gets all four.
		uint32_t needs = 0;
		const std::string src = ReadShaderSrc(info.fragmentShaderFile);
		auto usesSampler = [&src](const char *name) {
			size_t pos = 0;
			const size_t len = strlen(name);
			while ((pos = src.find(name, pos)) != std::string::npos) {
				const bool beforeOk = pos == 0 || !(isalnum((unsigned char)src[pos - 1]) || src[pos - 1] == '_');
				const size_t after = pos + len;
				const bool afterOk = after >= src.size() || !(isalnum((unsigned char)src[after]) || src[after] == '_');
				if (beforeOk && afterOk) {
					return true;
				}
				pos += len;
			}
			return false;
		};
		if (usesSampler("sampler3")) needs |= ADVANCE_NEED_DEPTH;
		if (usesSampler("sampler4")) needs |= ADVANCE_NEED_NORMAL;
		if (usesSampler("sampler5")) needs |= ADVANCE_NEED_MATERIAL;
		if (usesSampler("sampler6")) needs |= ADVANCE_NEED_VCOLOR;
		if (usesSampler("sampler7")) needs |= ADVANCE_NEED_UIMASK;
		if (info.requiresDepth) needs |= ADVANCE_NEED_DEPTH;
		if (info.requiresNormal) needs |= ADVANCE_NEED_NORMAL;
		if (needs == 0) {
			needs = ADVANCE_NEED_ALL;
		}
		advanceNeeds_ |= needs;
	}
	advanceCaptureMode_ = config.bAdvanceCaptureGBuffer;
	// Hybrid buffers: depth from the presentation depth attachment
	// (exact, stable), normal/material/vertex-color from capture
	// replay of the physical GE vertex geometry. Screen-space
	// normal reconstruction from depth reads as an emboss effect
	// with shifted chromatic edges, which ruins detail shaders;
	// the vertex/face normal is the physically accurate buffer.
	// The experimental checkbox additionally forces depth through
	// capture. A depth-only chain captures nothing at all.
	advanceCaptureNeeds_ = advanceCaptureMode_ ? advanceNeeds_
		: (advanceNeeds_ & (ADVANCE_NEED_NORMAL | ADVANCE_NEED_MATERIAL | ADVANCE_NEED_VCOLOR | ADVANCE_NEED_UIMASK));
	if (advanceBuffersNeeded_) {
		if (!CompileAdvancePipelines()) {
			// Keep the chain running; sampler3/4 fall back to the source color.
			ERROR_LOG(Log::FrameBuf, "Advance depth/normal pipelines failed to compile, buffers disabled");
			advanceBuffersNeeded_ = false;
		} else if (advanceCaptureNeeds_ != 0) {
			const bool compact = (advanceNeeds_ & (ADVANCE_NEED_MATERIAL | ADVANCE_NEED_VCOLOR)) == 0;
			if (!CompileAdvanceGBufferPipeline(compact)) {
				// Capture unavailable: depth still works, normal
				// falls back to screen-space reconstruction.
				ERROR_LOG(Log::FrameBuf, "Advance G-buffer pipeline failed to compile, normal falls back to reconstruction");
				advanceCaptureNeeds_ = 0;
				advanceCaptureMode_ = false;
			}
		}
	}
	AdvanceCaptureSetEnabled(advanceBuffersNeeded_ && advanceCaptureNeeds_ != 0, advanceCaptureNeeds_);
	AdvanceSetDepthTracking(advanceBuffersNeeded_);

	usePostShader_ = true;
	return true;
}

// Advance shaders: SettingDefineN in the ini injects "#define NAME <int>"
// (ReShade-style preprocessor control). Pipelines are rebuilt from scratch in
// UpdatePostShader() on every GPU_CONFIG_CHANGED, with no name-only cache, so
// changing a define setting in the UI and notifying is enough to recompile.
static bool IsValidDefineName(const std::string &name) {
	if (name.empty() || (name[0] >= '0' && name[0] <= '9')) {
		return false;
	}
	for (char c : name) {
		const bool ok = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '_';
		if (!ok) {
			return false;
		}
	}
	return true;
}

static std::string InjectSettingDefines(const std::string &src, const ShaderInfo *shaderInfo) {
	if (src.empty()) {
		return src;
	}
	std::string defines;
	for (size_t i = 0; i < ARRAY_SIZE(shaderInfo->settings); ++i) {
		const auto &setting = shaderInfo->settings[i];
		if (setting.defineName.empty()) {
			continue;
		}
		if (!IsValidDefineName(setting.defineName)) {
			WARN_LOG(Log::FrameBuf, "Ignoring invalid SettingDefine '%s' in shader '%s'", setting.defineName.c_str(), shaderInfo->section.c_str());
			continue;
		}
		char suffix[32];
		snprintf(suffix, sizeof(suffix), "SettingCurrentValue%d", (int)i + 1);
		const int value = (int)lroundf(GetShaderSettingValue(shaderInfo, (int)i, suffix));
		defines += "#define " + setting.defineName + " " + std::to_string(value) + "\n";
	}
	if (defines.empty()) {
		return src;
	}
	// #version must stay first if the shader declares one.
	if (src.rfind("#version", 0) == 0) {
		const size_t eol = src.find('\n');
		if (eol != std::string::npos) {
			return src.substr(0, eol + 1) + defines + src.substr(eol + 1);
		}
	}
	return defines + src;
}

bool PresentationCommon::CompilePostShader(const ShaderInfo *shaderInfo, Draw::Pipeline **outPipeline) const {
	_assert_(shaderInfo);

	std::string vsSourceGLSL = InjectSettingDefines(ReadShaderSrc(shaderInfo->vertexShaderFile), shaderInfo);
	std::string fsSourceGLSL = InjectSettingDefines(ReadShaderSrc(shaderInfo->fragmentShaderFile), shaderInfo);
	if (vsSourceGLSL.empty() || fsSourceGLSL.empty()) {
		return false;
	}

	std::string vsError;
	std::string fsError;

	// All post shaders are written in GLSL 1.0 so that's what we pass in here as a "from" language.
	Draw::ShaderModule *vs = CompileShaderModule(ShaderStage::Vertex, GLSL_1xx, vsSourceGLSL, &vsError);
	Draw::ShaderModule *fs = CompileShaderModule(ShaderStage::Fragment, GLSL_1xx, fsSourceGLSL, &fsError);

	// Don't worry, CompileShaderModule makes sure they get freed if one succeeded.
	if (!fs || !vs) {
		std::string errorString = vsError + "\n" + fsError;
		// DO NOT turn this into an ERROR_LOG_REPORT, as it will pollute our logs with all kinds of
		// user shader experiments.
		ERROR_LOG(Log::FrameBuf, "Failed to build post-processing program from %s and %s!\n%s", shaderInfo->vertexShaderFile.c_str(), shaderInfo->fragmentShaderFile.c_str(), errorString.c_str());
		ShowPostShaderError(errorString);
		return false;
	}

	UniformBufferDesc postShaderDesc{ sizeof(PostShaderUniforms), {
		{ "gl_HalfPixel", 0, -1, UniformType::FLOAT4, offsetof(PostShaderUniforms, gl_HalfPixel) },
		{ "u_texelDelta", 1, 1, UniformType::FLOAT2, offsetof(PostShaderUniforms, texelDelta) },
		{ "u_pixelDelta", 2, 2, UniformType::FLOAT2, offsetof(PostShaderUniforms, pixelDelta) },
		{ "u_time", 3, 3, UniformType::FLOAT4, offsetof(PostShaderUniforms, time) },
		{ "u_timeDelta", 4, 4, UniformType::FLOAT4, offsetof(PostShaderUniforms, timeDelta) },
		{ "u_setting", 5, 5, UniformType::FLOAT4, offsetof(PostShaderUniforms, setting) },
		{ "u_setting2", 6, 6, UniformType::FLOAT4, offsetof(PostShaderUniforms, setting2) },
		{ "u_depthParams", 7, 7, UniformType::FLOAT4, offsetof(PostShaderUniforms, depthParams) },
		{ "u_video", 8, 8, UniformType::FLOAT1, offsetof(PostShaderUniforms, video) },
		{ "u_vr", 9, 9, UniformType::FLOAT1, offsetof(PostShaderUniforms, vr) },
		{ "u_lightPos[0]", 10, 10, UniformType::FLOAT4, offsetof(PostShaderUniforms, lightPos) },
		{ "u_lightPos[1]", 11, 11, UniformType::FLOAT4, offsetof(PostShaderUniforms, lightPos) + 16 },
		{ "u_lightPos[2]", 12, 12, UniformType::FLOAT4, offsetof(PostShaderUniforms, lightPos) + 32 },
		{ "u_lightPos[3]", 13, 13, UniformType::FLOAT4, offsetof(PostShaderUniforms, lightPos) + 48 },
		{ "u_lightDir[0]", 14, 14, UniformType::FLOAT4, offsetof(PostShaderUniforms, lightDir) },
		{ "u_lightDir[1]", 15, 15, UniformType::FLOAT4, offsetof(PostShaderUniforms, lightDir) + 16 },
		{ "u_lightDir[2]", 16, 16, UniformType::FLOAT4, offsetof(PostShaderUniforms, lightDir) + 32 },
		{ "u_lightDir[3]", 17, 17, UniformType::FLOAT4, offsetof(PostShaderUniforms, lightDir) + 48 },
		{ "u_lightColor[0]", 18, 18, UniformType::FLOAT4, offsetof(PostShaderUniforms, lightColor) },
		{ "u_lightColor[1]", 19, 19, UniformType::FLOAT4, offsetof(PostShaderUniforms, lightColor) + 16 },
		{ "u_lightColor[2]", 20, 20, UniformType::FLOAT4, offsetof(PostShaderUniforms, lightColor) + 32 },
		{ "u_lightColor[3]", 21, 21, UniformType::FLOAT4, offsetof(PostShaderUniforms, lightColor) + 48 },
		{ "u_lightAmbient[0]", 22, 22, UniformType::FLOAT4, offsetof(PostShaderUniforms, lightAmbient) },
		{ "u_lightAmbient[1]", 23, 23, UniformType::FLOAT4, offsetof(PostShaderUniforms, lightAmbient) + 16 },
		{ "u_lightAmbient[2]", 24, 24, UniformType::FLOAT4, offsetof(PostShaderUniforms, lightAmbient) + 32 },
		{ "u_lightAmbient[3]", 25, 25, UniformType::FLOAT4, offsetof(PostShaderUniforms, lightAmbient) + 48 },
		{ "u_lightSpecular[0]", 26, 26, UniformType::FLOAT4, offsetof(PostShaderUniforms, lightSpecular) },
		{ "u_lightSpecular[1]", 27, 27, UniformType::FLOAT4, offsetof(PostShaderUniforms, lightSpecular) + 16 },
		{ "u_lightSpecular[2]", 28, 28, UniformType::FLOAT4, offsetof(PostShaderUniforms, lightSpecular) + 32 },
		{ "u_lightSpecular[3]", 29, 29, UniformType::FLOAT4, offsetof(PostShaderUniforms, lightSpecular) + 48 },
		{ "u_ambientColor", 30, 30, UniformType::FLOAT4, offsetof(PostShaderUniforms, ambientColor) },
		{ "u_materialAmbient", 31, 31, UniformType::FLOAT4, offsetof(PostShaderUniforms, materialAmbient) },
		{ "u_materialDiffuse", 32, 32, UniformType::FLOAT4, offsetof(PostShaderUniforms, materialDiffuse) },
		{ "u_materialSpecular", 33, 33, UniformType::FLOAT4, offsetof(PostShaderUniforms, materialSpecular) },
		{ "u_materialEmissive", 34, 34, UniformType::FLOAT4, offsetof(PostShaderUniforms, materialEmissive) },
		{ "u_cameraPos", 35, 35, UniformType::FLOAT4, offsetof(PostShaderUniforms, cameraPos) },
		{ "u_lightState", 36, 36, UniformType::FLOAT4, offsetof(PostShaderUniforms, lightState) },
		{ "u_projParams", 37, 37, UniformType::FLOAT4, offsetof(PostShaderUniforms, projParams) },
	} };

	Draw::Pipeline *pipeline = CreatePipeline({ vs, fs }, true, &postShaderDesc);

	fs->Release();
	vs->Release();

	if (!pipeline)
		return false;

	*outPipeline = pipeline;
	return true;
}

bool PresentationCommon::BuildPostShader(const DisplayLayoutConfig &config, const ShaderInfo *shaderInfo, const ShaderInfo * next, Draw::Pipeline **outPipeline) {
	if (!CompilePostShader(shaderInfo, outPipeline)) {
		return false;
	}

	if (!shaderInfo->outputResolution || next) {
		int nextWidth = renderWidth_;
		int nextHeight = renderHeight_;

		// When chaining, we use the previous resolution as a base, rather than the render resolution.
		if (!postShaderFramebuffers_.empty())
			draw_->GetFramebufferDimensions(postShaderFramebuffers_.back(), &nextWidth, &nextHeight);

		if (next && next->isUpscalingFilter) {
			// Force 1x for this shader, so the next can upscale.
			const bool isPortrait = config.InternalRotationIsPortrait();
			nextWidth = isPortrait ? 272 : 480;
			nextHeight = isPortrait ? 480 : 272;
		} else if (next && next->SSAAFilterLevel >= 2) {
			// Increase the resolution this shader outputs for the next to SSAA.
			nextWidth *= next->SSAAFilterLevel;
			nextHeight *= next->SSAAFilterLevel;
		} else if (shaderInfo->outputResolution) {
			// If the current shader uses output res (not next), we will use output res for it.
			const OutputParams output = GetOutput();
			FRect rc;
			FRect frame = GetScreenFrame(config.bIgnoreScreenInsets, output);
			CalculateDisplayOutputRect(config, &rc, 480.0f, 272.0f, frame, config.iInternalScreenRotation, output.orientation);
			nextWidth = (int)rc.w;
			nextHeight = (int)rc.h;
		}

		if (!AllocateFramebuffer(nextWidth, nextHeight)) {
			(*outPipeline)->Release();
			*outPipeline = nullptr;
			return false;
		}
	}

	return true;
}

bool PresentationCommon::AllocateFramebuffer(int w, int h) {
	using namespace Draw;

	// First, let's try to find a framebuffer of the right size that is NOT the most recent.
	Framebuffer *last = postShaderFramebuffers_.empty() ? nullptr : postShaderFramebuffers_.back();
	for (const auto &prev : postShaderFBOUsage_) {
		if (prev.w == w && prev.h == h && prev.fbo != last) {
			// Great, this one's perfect.  Ref it for when we release.
			prev.fbo->AddRef();
			postShaderFramebuffers_.push_back(prev.fbo);
			return true;
		}
	}

	// No depth/stencil for post processing
	Draw::Framebuffer *fbo = draw_->CreateFramebuffer({ w, h, 1, 1, 0, false, "presentation" });
	if (!fbo) {
		return false;
	}

	postShaderFBOUsage_.push_back({ fbo, w, h });
	postShaderFramebuffers_.push_back(fbo);
	return true;
}

void PresentationCommon::ShowPostShaderError(const std::string &errorString) {
	// let's show the first line of the error string as an OSM.
	std::set<std::string> blacklistedLines;
	// These aren't useful to show, skip to the first interesting line.
	blacklistedLines.insert("Fragment shader failed to compile with the following errors:");
	blacklistedLines.insert("Vertex shader failed to compile with the following errors:");
	blacklistedLines.insert("Compile failed.");
	blacklistedLines.insert("");

	std::string firstLine;
	size_t start = 0;
	for (size_t i = 0; i < errorString.size(); i++) {
		if (errorString[i] == '\n' && i == start) {
			start = i + 1;
		} else if (errorString[i] == '\n') {
			firstLine = errorString.substr(start, i - start);
			if (blacklistedLines.find(firstLine) == blacklistedLines.end()) {
				break;
			}
			start = i + 1;
			firstLine.clear();
		}
	}
	if (!firstLine.empty()) {
		g_OSD.Show(OSDType::MESSAGE_ERROR_DUMP, "Post-shader error: " + firstLine + "...:\n" + errorString, 10.0f);
	} else {
		g_OSD.Show(OSDType::MESSAGE_ERROR, "Post-shader error, see log for details", 10.0f);
	}
}

void PresentationCommon::DeviceLost() {
	DestroyDeviceObjects();
	draw_ = nullptr;
}

void PresentationCommon::DeviceRestore(Draw::DrawContext *draw) {
	draw_ = draw;
	CreateDeviceObjects();
}

Draw::Pipeline *PresentationCommon::CreatePipeline(std::vector<Draw::ShaderModule *> shaders, bool postShader, const UniformBufferDesc *uniformDesc, bool alphaBlend) const {
	using namespace Draw;

	Semantic pos = SEM_POSITION;
	Semantic tc = SEM_TEXCOORD0;
	// Shader translation marks these both as "TEXCOORDs" on HLSL...
	if (postShader && lang_ == HLSL_D3D11) {
		pos = SEM_TEXCOORD0;
		tc = SEM_TEXCOORD1;
	}

	// TODO: Maybe get rid of color0.
	InputLayoutDesc inputDesc = {
		sizeof(Vertex),
		{
			{ pos, DataFormat::R32G32B32_FLOAT, 0 },
			{ tc, DataFormat::R32G32_FLOAT, 12 },
			{ SEM_COLOR0, DataFormat::R8G8B8A8_UNORM, 20 },
		},
	};

	InputLayout *inputLayout = draw_->CreateInputLayout(inputDesc);
	DepthStencilState *depth = draw_->CreateDepthStencilState({ false, false, Comparison::LESS });
	BlendState *blendstateOff = alphaBlend ?
		draw_->CreateBlendState({ true, 0xF, BlendFactor::SRC_ALPHA, BlendFactor::ONE_MINUS_SRC_ALPHA, BlendOp::ADD, BlendFactor::ONE, BlendFactor::ONE_MINUS_SRC_ALPHA, BlendOp::ADD }) :
		// The PSP's alpha is its stencil. Where the window is shown with its alpha, keep the clear's 1 instead.
		draw_->CreateBlendState({ false, draw_->GetBugs().Has(Bugs::WINDOW_ALPHA_SHOWN) ? 0x7 : 0xF });
	RasterState *rasterNoCull = draw_->CreateRasterState({});

	PipelineDesc pipelineDesc{ Primitive::TRIANGLE_STRIP, shaders, inputLayout, depth, blendstateOff, rasterNoCull, uniformDesc };
	Pipeline *pipeline = draw_->CreateGraphicsPipeline(pipelineDesc, "presentation");

	inputLayout->Release();
	depth->Release();
	blendstateOff->Release();
	rasterNoCull->Release();

	return pipeline;
}

void PresentationCommon::CreateDeviceObjects() {
	using namespace Draw;

	// Still hitting this somehow!
	_dbg_assert_(vdata_ == nullptr);

	// TODO: Could probably just switch to DrawUP, it's supported well by all backends now.
	vdata_ = draw_->CreateBuffer(sizeof(Vertex) * 12, BufferUsageFlag::DYNAMIC | BufferUsageFlag::VERTEXDATA);

	samplerNearest_ = draw_->CreateSamplerState({ TextureFilter::NEAREST, TextureFilter::NEAREST, TextureFilter::NEAREST, 0.0f, TextureAddressMode::CLAMP_TO_EDGE, TextureAddressMode::CLAMP_TO_EDGE, TextureAddressMode::CLAMP_TO_EDGE });
	samplerLinear_ = draw_->CreateSamplerState({ TextureFilter::LINEAR, TextureFilter::LINEAR, TextureFilter::LINEAR, 0.0f, TextureAddressMode::CLAMP_TO_EDGE, TextureAddressMode::CLAMP_TO_EDGE, TextureAddressMode::CLAMP_TO_EDGE });

	texColor_ = CreatePipeline({ draw_->GetVshaderPreset(VS_TEXTURE_COLOR_2D), draw_->GetFshaderPreset(FS_TEXTURE_COLOR_2D) }, false, &vsTexColBufDesc);
	texColorRBSwizzle_ = CreatePipeline({ draw_->GetVshaderPreset(VS_TEXTURE_COLOR_2D), draw_->GetFshaderPreset(FS_TEXTURE_COLOR_2D_RB_SWIZZLE) }, false, &vsTexColBufDesc);
	texColorBlend_ = CreatePipeline({ draw_->GetVshaderPreset(VS_TEXTURE_COLOR_2D), draw_->GetFshaderPreset(FS_TEXTURE_COLOR_2D) }, false, &vsTexColBufDesc, true);
	// Not lang_: the constructor gets here before the framebuffer manager calls SetLanguage.
	if (IsVREnabled() && draw_->GetShaderLanguageDesc().shaderLanguage == GLSL_VULKAN && draw_->GetDeviceCaps().multiViewSupported) {
		// FS_TEXTURE_COLOR_2D, sampling the layer of the eye being drawn.
		static const VaryingDef varyings[] = {
			{ "vec4", "oColor0", SEM_COLOR0, 0, "lowp" },
			{ "vec2", "oTexCoord0", SEM_TEXCOORD0, 1, "highp" },
		};
		static const SamplerDef samplers[] = {
			{ 0, "tex", SamplerFlags::ARRAY_ON_VULKAN },
		};
		char code[2048];
		ShaderWriter writer(code, draw_->GetShaderLanguageDesc(), ShaderStage::Fragment, Slice<const char *>::empty(), ShaderWriterFlags::FS_AUTO_STEREO);
		writer.DeclareSamplers(samplers);
		writer.BeginFSMain(Slice<UniformDef>::empty(), varyings);
		writer.C("vec4 col = ");
		writer.SampleTexture2D("tex", "oTexCoord0");
		writer.C(" * oColor0;\n");
		writer.C("col.rgb *= oColor0.a;\n");
		writer.EndFSMain("col");
		ShaderModule *fs = draw_->CreateShaderModule(ShaderStage::Fragment, lang_, (const uint8_t *)code, strlen(code), "present_stereo");
		if (fs) {
			texColorStereo_ = CreatePipeline({ draw_->GetVshaderPreset(VS_TEXTURE_COLOR_2D), fs }, false, &vsTexColBufDesc);
			fs->Release();
		}
	}
	overlayVdata_ = draw_->CreateBuffer(sizeof(Vertex) * 4, BufferUsageFlag::DYNAMIC | BufferUsageFlag::VERTEXDATA);
	// Not resetting restorePostShader_: after a device loss, BeginFrame uses it to bring the post-shader back.
}

template <typename T>
static void DoRelease(T *&obj) {
	if (obj)
		obj->Release();
	obj = nullptr;
}

template <typename T>
static void DoReleaseVector(std::vector<T *> &list) {
	for (auto &obj : list) {
		// Can be null when a creation failed partway.
		if (obj) {
			obj->Release();
		}
	}
	list.clear();
}

void PresentationCommon::DestroyDeviceObjects() {
	DoRelease(texColor_);
	DoRelease(texColorRBSwizzle_);
	DoRelease(texColorStereo_);
	DoRelease(texColorBlend_);
	DoRelease(overlayVdata_);
	DoRelease(overlayTexture_);
	overlayGeneration_ = 0xFFFFFFFF;
	DoRelease(samplerNearest_);
	DoRelease(samplerLinear_);
	DoRelease(vdata_);
	DoRelease(srcTexture_);
	DoRelease(srcFramebuffer_);

	restorePostShader_ = usePostShader_;
	DestroyPostShader();
	DestroyStereoShader();
}

void PresentationCommon::DestroyPostShader() {
	usePostShader_ = false;

	DoReleaseVector(postShaderPipelines_);
	DoReleaseVector(postShaderFramebuffers_);
	DoReleaseVector(previousFramebuffers_);
	DoRelease(advanceDepthFramebuffer_);
	DoRelease(advanceNormalFramebuffer_);
	DoRelease(advanceMaterialFramebuffer_);
	DoRelease(advanceVertexColorFramebuffer_);
	DoRelease(advanceUIMaskFramebuffer_);
	DoRelease(advanceDepthPipeline_);
	DoRelease(advanceNormalPipeline_);
	DoRelease(advanceGBufferPipeline_);
	DoRelease(advanceGBufferPipelineCompact_);
	DoRelease(advanceCaptureBuffer_);
	DoRelease(advanceAlphaAtlas_);
	advanceAlphaAtlasW_ = 0;
	advanceAlphaAtlasH_ = 0;
	advanceAtlasKey_ = 0;
	advanceCaptureBufferSize_ = 0;
	advanceAllocatedNeeds_ = 0;
	advanceBufferWidth_ = 0;
	advanceBufferHeight_ = 0;
	advanceBuffersNeeded_ = false;
	advanceCaptureNeeds_ = 0;
	advanceAllocatedCaptureDepth_ = false;
	advanceBuffersValid_ = false;
	advanceGBufferValid_ = false;
	advancePreparedFrameId_ = 0;
	advancePreparedValid_ = false;
	advancePreparedGBufferValid_ = false;
	advanceReplayLogged_ = false;
	advanceReplayVerts_.clear();
	advanceReplayVertsCompact_.clear();
	AdvanceCaptureSetEnabled(false);
	AdvanceSetDepthTracking(false);
	postShaderInfo_.clear();
	postShaderFBOUsage_.clear();
}

void PresentationCommon::DestroyStereoShader() {
	DoRelease(stereoPipeline_);
	delete stereoShaderInfo_;
	stereoShaderInfo_ = nullptr;
}

Draw::ShaderModule *PresentationCommon::CompileShaderModule(ShaderStage stage, ShaderLanguage lang, const std::string &src, std::string *errorString) const {
	std::string translated = src;
	if (lang != lang_) {
		// Gonna have to upconvert the shader.
		if (!TranslateShader(&translated, lang_, draw_->GetShaderLanguageDesc(), nullptr, src, lang, stage, errorString)) {
			ERROR_LOG(Log::FrameBuf, "Failed to translate post-shader. Error string: '%s'\nSource code:\n%s\n", errorString->c_str(), src.c_str());
			return nullptr;
		}
	}
	return draw_->CreateShaderModule(stage, lang_, (const uint8_t *)translated.c_str(), translated.size(), "postshader");
}

void PresentationCommon::SourceBlank() {
	DoRelease(srcTexture_);
	DoRelease(srcFramebuffer_);

	srcWidth_ = 0;
	srcHeight_ = 0;
}

// If texture == null, that means there's nothing to display, so we should show a black screen in CopyToOutput.
void PresentationCommon::SourceTexture(Draw::Texture *texture, int bufferWidth, int bufferHeight) {
	// AddRef before release and assign in case it's the same.
	texture->AddRef();

	DoRelease(srcTexture_);
	DoRelease(srcFramebuffer_);

	srcTexture_ = texture;
	srcWidth_ = bufferWidth;
	srcHeight_ = bufferHeight;
}

void PresentationCommon::SourceFramebuffer(Draw::Framebuffer *fb, int bufferWidth, int bufferHeight) {
	fb->AddRef();

	DoRelease(srcTexture_);
	DoRelease(srcFramebuffer_);

	srcFramebuffer_ = fb;
	srcWidth_ = bufferWidth;
	srcHeight_ = bufferHeight;
}

bool PresentationCommon::UseVRStereoSource() const {
#ifdef __LIBRETRO__
	if (lang_ == GLSL_VULKAN && Libretro::VRActive()) {
		return true;
	}
#endif
	return texColorStereo_ && !srcTexture_ && srcFramebuffer_ && srcFramebuffer_->Layers() > 1;
}

// Return value is if stereo binding succeeded.
bool PresentationCommon::BindSource(int binding, bool bindStereo) {
	if (srcTexture_) {
		draw_->BindTexture(binding, srcTexture_);
		return false;
	} else if (srcFramebuffer_) {
		if (bindStereo) {
			if (srcFramebuffer_->Layers() > 1) {
				draw_->BindFramebufferAsTexture(srcFramebuffer_, binding, Draw::Aspect::COLOR_BIT, Draw::ALL_LAYERS);
				return true;
			} else {
				// Single layer. This might be from a post shader and those don't yet support stereo.
				draw_->BindFramebufferAsTexture(srcFramebuffer_, binding, Draw::Aspect::COLOR_BIT, 0);
				return false;
			}
		} else {
			draw_->BindFramebufferAsTexture(srcFramebuffer_, binding, Draw::Aspect::COLOR_BIT, 0);
			return false;
		}
	} else {
		_assert_(false);
		return false;
	}
}


// Advance shaders default mode: built-in fullscreen passes that turn
// the source framebuffer's depth attachment (the exact depth the
// color pass wrote, so it cannot pop or flicker against the image)
// into sampler3 (linearized depth) and sampler4 (view-space normal
// reconstructed from that depth). The experimental capture mode
// replays GE draws instead; these passes are its fallback too.
static const char *advanceVertexShader = R"(
#ifdef GL_ES
precision mediump float;
precision mediump int;
#endif
attribute vec4 a_position;
attribute vec2 a_texcoord0;
varying vec2 v_texcoord0;
void main() {
	v_texcoord0 = a_texcoord0;
	gl_Position = a_position;
}
)";

static const char *advanceDepthFragmentShader = R"(
#ifdef GL_ES
precision highp float;
precision mediump int;
#endif
uniform sampler2D sampler0;
uniform vec4 u_depthParams;
varying vec2 v_texcoord0;
void main() {
	float raw = clamp(texture2D(sampler0, v_texcoord0).r, 0.0, 1.0);
	float nearZ = u_depthParams.x;
	float farZ = u_depthParams.y;
	// GE screen depth is clipZ/w mapped 0..1 for the standard
	// viewport, so the perspective inverse recovers view distance:
	// dist = near*far / (far - raw*(far-near)), raw 0 = near plane,
	// raw 1 = far plane / cleared sky.
	float dist = nearZ * farZ / max(farZ - raw * (farZ - nearZ), 0.0001);
	// .r log-encoded view depth: log(dist/near) / log(256), .g raw,
	// .b the same log depth for display. Linear normalized depth
	// does not survive an RGBA8 texture when the far plane is
	// infinite (a == -1, common on PSP) or tight: the whole scene
	// quantizes into the first few codes and the depth view is
	// black, or into the last few and it washes out white. Log
	// depth spreads near..near*256 evenly; sky (raw 1) is 1.
	float logd = clamp(log(max(dist, nearZ) / nearZ) / log(256.0), 0.0, 1.0);
	// Alpha packs the sub-code fraction of logd: RGBA8 alone
	// quantizes depth so coarsely that reconstructed normals are
	// flat facing blue with speckles. .r must be floored to a code
	// boundary: stored round-to-nearest plus fract() in .a would
	// double-count up to a full code, a sawtooth error that stripes
	// reconstructed normals in contour bands. logd = .r + .a / 255.
	float scaled = logd * 255.0;
	gl_FragColor = vec4(floor(scaled) / 255.0, raw, pow(logd, 1.8), fract(scaled));
}
)";

static const char *advanceNormalFragmentShader = R"(
#ifdef GL_ES
precision highp float;
precision mediump int;
#endif
uniform sampler2D sampler0;
uniform vec2 u_texelDelta;
varying vec2 v_texcoord0;
// sampler0 is the log-encoded depth texture
// (.r = floor(log(dist/near) / log(256) * 255) / 255, .a the
// sub-code fraction, so .r + .a / 255 is the precise log depth).
float logDepth(vec2 uv) {
	vec4 d = texture2D(sampler0, uv);
	return d.r + d.a / 255.0;
}
// Depth at a point, averaged over a short perpendicular span with
// bilateral weights. The packed depth still quantizes enough that
// a raw two-tap gradient stripes sloped ground in contour bands;
// averaging along the contour direction removes the sawtooth
// without blurring across silhouettes (far samples weigh ~0).
float logDepthSmooth(vec2 uv, vec2 perp, float ref) {
	float sum = 0.0;
	float wsum = 0.0;
	for (int i = -2; i <= 2; i++) {
		float l = logDepth(uv + perp * float(i));
		float dl = (l - ref) * 64.0;
		float w = 1.0 / (1.0 + dl * dl);
		sum += l * w;
		wsum += w;
	}
	return sum / wsum;
}
void main() {
	vec2 uv = v_texcoord0;
	// Raw depth 1 = cleared sky/background: no physical surface,
	// so no normal. vec4(0) (alpha 0) is the no-geometry marker,
	// same as the capture replay clear.
	if (texture2D(sampler0, uv).g >= 0.9999) {
		gl_FragColor = vec4(0.0);
		return;
	}
	float lc = logDepth(uv);
	// Wider footprint farther away, where one depth code spans
	// more screen rows and contour bands get dense.
	float stepTexels = 2.0 + lc * 6.0;
	vec2 step = u_texelDelta * stepTexels;
	vec2 perpX = vec2(0.0, u_texelDelta.y * 2.0);
	vec2 perpY = vec2(u_texelDelta.x * 2.0, 0.0);
	float lR = logDepthSmooth(uv + vec2(step.x, 0.0), perpX, lc);
	float lL = logDepthSmooth(uv - vec2(step.x, 0.0), perpX, lc);
	float lD = logDepthSmooth(uv + vec2(0.0, step.y), perpY, lc);
	float lU = logDepthSmooth(uv - vec2(0.0, step.y), perpY, lc);
	// Gradient of log depth per uv unit. Edge-aware: if one side
	// jumps (silhouette against sky/background), use the other
	// side one-sided instead of smearing a halo normal across it.
	float gx;
	if (abs(lR - lc) > 0.08 && abs(lL - lc) <= 0.08) {
		gx = (lc - lL) / step.x;
	} else if (abs(lL - lc) > 0.08 && abs(lR - lc) <= 0.08) {
		gx = (lR - lc) / step.x;
	} else {
		gx = (lR - lL) / (2.0 * step.x);
	}
	float gy;
	if (abs(lD - lc) > 0.08 && abs(lU - lc) <= 0.08) {
		gy = (lc - lU) / step.y;
	} else if (abs(lU - lc) > 0.08 && abs(lD - lc) <= 0.08) {
		gy = (lD - lc) / step.y;
	} else {
		gy = (lD - lU) / (2.0 * step.y);
	}
	// View position p = ray(uv) * dist, dist = near * 256^logd.
	// Tangents dp/du and dp/dv divided by dist (a positive scale,
	// so the cross product direction is unchanged):
	//   tx = dray/du + ray * ln(256) * gx
	// Working in log space keeps every intermediate small, which
	// also survives mediump on GLES drivers that ignore highp.
	// Nominal 60 degree vertical FOV; uv y grows downward on
	// screen, view y grows up.
	float aspect = u_texelDelta.y / max(u_texelDelta.x, 0.000001);
	vec2 ndc = uv * 2.0 - 1.0;
	vec3 ray = vec3(ndc.x * aspect * 0.577, -ndc.y * 0.577, -1.0);
	vec3 tx = vec3(2.0 * aspect * 0.577, 0.0, 0.0) + ray * (5.545 * gx);
	vec3 ty = vec3(0.0, -2.0 * 0.577, 0.0) + ray * (5.545 * gy);
	// ty points down-screen; cross(ty, tx) faces the camera (+z)
	// for a front-facing surface and up (+y, green) for ground.
	vec3 n = cross(ty, tx);
	float len = length(n);
	n = len > 0.000001 ? n / len : vec3(0.0, 0.0, 1.0);
	gl_FragColor = vec4(n * 0.5 + 0.5, 1.0);
}
)";

bool PresentationCommon::ShaderNeedsAdvanceBuffers(const ShaderInfo *shaderInfo) {
	return shaderInfo && (shaderInfo->advance || shaderInfo->requiresDepth || shaderInfo->requiresNormal);
}

bool PresentationCommon::CompileAdvancePipelines() {
	const bool needNormal = (advanceNeeds_ & ADVANCE_NEED_NORMAL) != 0;
	// The normal pass reads the depth buffer, so a normal-only chain
	// still needs the depth pipeline (and PrepareAdvanceBuffersImpl
	// bails without it, silently binding the source color as the
	// normal).
	const bool needDepth = (advanceNeeds_ & ADVANCE_NEED_DEPTH) != 0 || needNormal;
	if ((!needDepth || advanceDepthPipeline_) && (!needNormal || advanceNormalPipeline_)) {
		return true;
	}
	UniformBufferDesc postShaderDesc{ sizeof(PostShaderUniforms), {
		{ "gl_HalfPixel", 0, -1, UniformType::FLOAT4, offsetof(PostShaderUniforms, gl_HalfPixel) },
		{ "u_texelDelta", 1, 1, UniformType::FLOAT2, offsetof(PostShaderUniforms, texelDelta) },
		{ "u_pixelDelta", 2, 2, UniformType::FLOAT2, offsetof(PostShaderUniforms, pixelDelta) },
		{ "u_time", 3, 3, UniformType::FLOAT4, offsetof(PostShaderUniforms, time) },
		{ "u_timeDelta", 4, 4, UniformType::FLOAT4, offsetof(PostShaderUniforms, timeDelta) },
		{ "u_setting", 5, 5, UniformType::FLOAT4, offsetof(PostShaderUniforms, setting) },
		{ "u_setting2", 6, 6, UniformType::FLOAT4, offsetof(PostShaderUniforms, setting2) },
		{ "u_depthParams", 7, 7, UniformType::FLOAT4, offsetof(PostShaderUniforms, depthParams) },
		{ "u_video", 8, 8, UniformType::FLOAT1, offsetof(PostShaderUniforms, video) },
		{ "u_vr", 9, 9, UniformType::FLOAT1, offsetof(PostShaderUniforms, vr) },
	} };

	auto compile = [&](const char *fsSrc, Draw::Pipeline **out) {
		std::string vsError, fsError;
		Draw::ShaderModule *vs = CompileShaderModule(ShaderStage::Vertex, GLSL_1xx, advanceVertexShader, &vsError);
		Draw::ShaderModule *fs = CompileShaderModule(ShaderStage::Fragment, GLSL_1xx, fsSrc, &fsError);
		if (!vs || !fs) {
			ERROR_LOG(Log::FrameBuf, "Advance buffer shader failed: %s %s", vsError.c_str(), fsError.c_str());
			if (vs) vs->Release();
			if (fs) fs->Release();
			return false;
		}
		*out = CreatePipeline({ vs, fs }, true, &postShaderDesc);
		vs->Release();
		fs->Release();
		return *out != nullptr;
	};

	if (needDepth && !advanceDepthPipeline_ && !compile(advanceDepthFragmentShader, &advanceDepthPipeline_)) {
		return false;
	}
	if (needNormal && !advanceNormalPipeline_ && !compile(advanceNormalFragmentShader, &advanceNormalPipeline_)) {
		return false;
	}
	return true;
}

// Advance shaders phase 2b: replay captured GE 3D draws (already in clip
// space, with view-space normals) into G-buffer targets. One pipeline,
// four passes selected by u_setting.x: 0 depth, 1 normal, 2 material,
// 3 vertex color. u_setting.y/z map raw depth 0..1 to the backend's
// clip z range.
static const char *advanceGBufferVertexShader = R"(
#ifdef GL_ES
precision highp float;
precision mediump int;
#endif
attribute vec4 Position;
attribute vec4 Normal;
attribute vec4 Color0;
attribute vec4 Color1;
attribute vec2 TexCoord0;
uniform vec4 u_setting;
varying vec4 v_texcoord0;
varying vec4 v_texcoord1;
varying vec4 v_texcoord2;
varying vec4 v_texcoord3;
void main() {
	v_texcoord0 = Normal;
	v_texcoord1 = Color0;
	v_texcoord2 = Color1;
	v_texcoord3 = vec4(TexCoord0, Position.z / max(Position.w, 0.000001), 0.0);
	gl_Position = vec4(Position.x, Position.y, Position.z * u_setting.y + u_setting.z * Position.w, Position.w);
}
)";

// Compact layout (depth/normal only): no Color0/Color1 attributes.
static const char *advanceGBufferVertexShaderCompact = R"(
#ifdef GL_ES
precision highp float;
precision mediump int;
#endif
attribute vec4 Position;
attribute vec4 Normal;
attribute vec2 TexCoord0;
uniform vec4 u_setting;
varying vec4 v_texcoord0;
varying vec4 v_texcoord1;
varying vec4 v_texcoord2;
varying vec4 v_texcoord3;
void main() {
	v_texcoord0 = Normal;
	v_texcoord1 = vec4(0.0);
	v_texcoord2 = vec4(0.0);
	v_texcoord3 = vec4(TexCoord0, Position.z / max(Position.w, 0.000001), 0.0);
	gl_Position = vec4(Position.x, Position.y, Position.z * u_setting.y + u_setting.z * Position.w, Position.w);
}
)";

static const char *advanceGBufferFragmentShader = R"(
#ifdef GL_ES
precision highp float;
precision mediump int;
#endif
uniform sampler2D sampler0;
uniform vec4 u_setting;
varying vec4 v_texcoord0;
varying vec4 v_texcoord1;
varying vec4 v_texcoord2;
varying vec4 v_texcoord3;
void main() {
	// Alpha-test mask atlas (see AdvanceCapture): uv was remapped into
	// the atlas at upload; non-alpha-tested verts point at an opaque
	// texel, so this discard only cuts alpha-tested geometry.
	if (texture2D(sampler0, v_texcoord3.xy).a < 0.5) {
		discard;
	}
	if (u_setting.x < 0.5) {
		// Depth: .r log-encoded view depth, .g raw depth, .b the
		// same log depth for display (same contract as
		// presentation mode).
		float logd = clamp(v_texcoord0.w, 0.0, 1.0);
		float scaled = logd * 255.0;
		gl_FragColor = vec4(floor(scaled) / 255.0, gl_FragCoord.z, pow(logd, 1.8), fract(scaled));
	} else if (u_setting.x < 1.5) {
		vec3 n = v_texcoord0.xyz;
		float len = length(n);
		n = len > 0.0001 ? n / len : vec3(0.0, 0.0, 1.0);
		gl_FragColor = vec4(n * 0.5 + 0.5, 1.0);
	} else if (u_setting.x < 2.5) {
		gl_FragColor = v_texcoord1;
	} else if (u_setting.x < 3.5) {
		gl_FragColor = v_texcoord2;
	} else {
		// ui_mask: alpha-weighted white where UI/HUD covers the
		// pixel (v_texcoord0.x carries vertex/material alpha).
		if (v_texcoord0.x < 0.1) {
			discard;
		}
		gl_FragColor = vec4(v_texcoord0.x);
	}
}
)";

bool PresentationCommon::CompileAdvanceGBufferPipeline(bool compact) {
	Draw::Pipeline *&pipelineSlot = compact ? advanceGBufferPipelineCompact_ : advanceGBufferPipeline_;
	if (pipelineSlot) {
		return true;
	}
	UniformBufferDesc uniformDesc{ sizeof(PostShaderUniforms), {
		{ "gl_HalfPixel", 0, -1, UniformType::FLOAT4, offsetof(PostShaderUniforms, gl_HalfPixel) },
		{ "u_texelDelta", 1, 1, UniformType::FLOAT2, offsetof(PostShaderUniforms, texelDelta) },
		{ "u_pixelDelta", 2, 2, UniformType::FLOAT2, offsetof(PostShaderUniforms, pixelDelta) },
		{ "u_time", 3, 3, UniformType::FLOAT4, offsetof(PostShaderUniforms, time) },
		{ "u_timeDelta", 4, 4, UniformType::FLOAT4, offsetof(PostShaderUniforms, timeDelta) },
		{ "u_setting", 5, 5, UniformType::FLOAT4, offsetof(PostShaderUniforms, setting) },
		{ "u_setting2", 6, 6, UniformType::FLOAT4, offsetof(PostShaderUniforms, setting2) },
		{ "u_depthParams", 7, 7, UniformType::FLOAT4, offsetof(PostShaderUniforms, depthParams) },
		{ "u_video", 8, 8, UniformType::FLOAT1, offsetof(PostShaderUniforms, video) },
		{ "u_vr", 9, 9, UniformType::FLOAT1, offsetof(PostShaderUniforms, vr) },
	} };

	std::string vsError, fsError;
	Draw::ShaderModule *vs = CompileShaderModule(ShaderStage::Vertex, GLSL_1xx,
		compact ? advanceGBufferVertexShaderCompact : advanceGBufferVertexShader, &vsError);
	Draw::ShaderModule *fs = CompileShaderModule(ShaderStage::Fragment, GLSL_1xx, advanceGBufferFragmentShader, &fsError);
	if (!vs || !fs) {
		ERROR_LOG(Log::FrameBuf, "Advance G-buffer shader failed: %s %s", vsError.c_str(), fsError.c_str());
		if (vs) vs->Release();
		if (fs) fs->Release();
		return false;
	}

	using namespace Draw;
	InputLayoutDesc inputDesc = compact ? InputLayoutDesc{
		sizeof(AdvanceCaptureVertexCompact),
		{
			{ SEM_POSITION, DataFormat::R32G32B32A32_FLOAT, 0 },
			{ SEM_NORMAL, DataFormat::R32G32B32A32_FLOAT, 16 },
			{ SEM_TEXCOORD0, DataFormat::R32G32_FLOAT, 32 },
		},
	} : InputLayoutDesc{
		sizeof(AdvanceCaptureVertex),
		{
			{ SEM_POSITION, DataFormat::R32G32B32A32_FLOAT, 0 },
			{ SEM_NORMAL, DataFormat::R32G32B32A32_FLOAT, 16 },
			{ SEM_COLOR0, DataFormat::R32G32B32A32_FLOAT, 32 },
			{ SEM_COLOR1, DataFormat::R32G32B32A32_FLOAT, 48 },
			{ SEM_TEXCOORD0, DataFormat::R32G32_FLOAT, 64 },
		},
	};
	InputLayout *inputLayout = draw_->CreateInputLayout(inputDesc);
	DepthStencilState *depth = draw_->CreateDepthStencilState({ true, true, Comparison::LESS_EQUAL });
	BlendState *blendOff = draw_->CreateBlendState({ false, 0xF });
	RasterState *rasterNoCull = draw_->CreateRasterState({});
	PipelineDesc pipelineDesc{ Primitive::TRIANGLE_LIST, { vs, fs }, inputLayout, depth, blendOff, rasterNoCull, &uniformDesc };
	pipelineSlot = draw_->CreateGraphicsPipeline(pipelineDesc, compact ? "advance_gbuffer_compact" : "advance_gbuffer");
	inputLayout->Release();
	depth->Release();
	blendOff->Release();
	rasterNoCull->Release();
	vs->Release();
	fs->Release();
	return pipelineSlot != nullptr;
}

bool PresentationCommon::PrepareAdvanceGBuffer(int w, int h, const AdvanceCaptureFrame &capture) {
	advanceGBufferValid_ = false;
	advancePassCount_ = 0;
	const bool compact = capture.compact();
	const bool wantUIMask = (advanceCaptureNeeds_ & ADVANCE_NEED_UIMASK) != 0 && advanceUIMaskFramebuffer_;
	if ((capture.empty() && !(wantUIMask && !capture.uiVerts.empty())) || !CompileAdvanceGBufferPipeline(compact)) {
		return false;
	}
	if (wantUIMask) {
		CompileAdvanceGBufferPipeline(true);  // UI verts are compact
	}
	uint32_t dominantAddr = 0;
	int dominantRtW = 0, dominantRtH = 0;
	capture.DominantTarget(&dominantAddr, &dominantRtW, &dominantRtH);
	const uint32_t needs = advanceCaptureNeeds_ ? advanceCaptureNeeds_ : (uint32_t)ADVANCE_NEED_ALL;
	// Targets are allocated by PrepareAdvanceBuffersImpl, shared
	// with the presentation depth pass.
	if (((needs & ADVANCE_NEED_DEPTH) && !advanceDepthFramebuffer_) ||
			((needs & ADVANCE_NEED_NORMAL) && !advanceNormalFramebuffer_) ||
			((needs & ADVANCE_NEED_MATERIAL) && !advanceMaterialFramebuffer_) ||
			((needs & ADVANCE_NEED_VCOLOR) && !advanceVertexColorFramebuffer_)) {
		return false;
	}

	// Pack this frame's alpha-test masks into one atlas so replay stays
	// a single Draw per pass. Texel (0,0) is opaque (non-alpha-tested
	// verts point there), texel (1,0) is transparent (alpha test NEVER).
	// The packed set is hashed: while the same masks recur (the common
	// case, thanks to the capture-side mask cache), the atlas texture
	// is reused instead of repacked and re-uploaded every frame.
	struct AtlasRect { int x, y; bool placed; };
	std::vector<AtlasRect> atlasRects(capture.alphaTextures.size(), {0, 0, false});
	const int atlasW = 1024;
	// 4px edge-replicated padding per mask: the atlas is mipmapped
	// (see below), and without padding neighbouring masks bleed
	// into each other at coarse mips, making cutout edges crawl.
	constexpr int atlasPad = 4;
	int shelfX = 2 + atlasPad, shelfY = atlasPad, shelfH = 1;
	for (size_t i = 0; i < capture.alphaTextures.size(); i++) {
		const auto &tex = capture.alphaTextures[i];
		if (tex->width + 2 * atlasPad > atlasW) {
			continue;
		}
		if (shelfX + tex->width + atlasPad > atlasW) {
			shelfY += shelfH + 2 * atlasPad;
			shelfX = atlasPad;
			shelfH = 0;
		}
		atlasRects[i] = {shelfX, shelfY, true};
		shelfX += tex->width + 2 * atlasPad;
		shelfH = std::max(shelfH, tex->height);
	}
	const int atlasH = std::max(1, shelfY + shelfH + atlasPad);
	bool needAtlas = capture.alphaDraws > 0;
	uint64_t atlasKey = 1469598103934665603ull;
	if (needAtlas) {
		for (const auto &tex : capture.alphaTextures) {
			atlasKey ^= tex->key + (uint64_t)tex->width * 1315423911ull + (uint64_t)tex->height;
			atlasKey *= 1099511628211ull;
		}
		atlasKey ^= (uint64_t)atlasH;
	}
	const bool atlasReusable = needAtlas && advanceAlphaAtlas_ && atlasKey == advanceAtlasKey_ &&
		advanceAlphaAtlasW_ == atlasW && advanceAlphaAtlasH_ == atlasH;
	if (needAtlas && !atlasReusable) {
		std::vector<uint8_t> atlas((size_t)atlasW * atlasH * 4, 0);
		auto setTexel = [&](int x, int y, uint8_t a) {
			uint8_t *p = &atlas[((size_t)y * atlasW + x) * 4];
			p[0] = p[1] = p[2] = 255;
			p[3] = a;
		};
		setTexel(0, 0, 255);
		// (1,0) stays transparent.
		for (size_t i = 0; i < capture.alphaTextures.size(); i++) {
			if (!atlasRects[i].placed) {
				continue;
			}
			const auto &tex = capture.alphaTextures[i];
			for (int y = -atlasPad; y < tex->height + atlasPad; y++) {
				const int cy = std::max(0, std::min(tex->height - 1, y));
				uint8_t *dst = &atlas[((size_t)(atlasRects[i].y + y) * atlasW + atlasRects[i].x - atlasPad) * 4];
				const uint8_t *src = &tex->passMask[(size_t)cy * tex->width];
				for (int x = -atlasPad; x < tex->width + atlasPad; x++) {
					const int cx = std::max(0, std::min(tex->width - 1, x));
					uint8_t *px = dst + (x + atlasPad) * 4;
					px[0] = px[1] = px[2] = 255;
					px[3] = src[cx];
				}
			}
		}
		DoRelease(advanceAlphaAtlas_);
		Draw::TextureDesc desc{};
		desc.type = Draw::TextureType::LINEAR2D;
		desc.format = Draw::DataFormat::R8G8B8A8_UNORM;
		desc.width = atlasW;
		desc.height = atlasH;
		desc.depth = 1;
		// Replay is full source resolution now, so the alpha test
		// is evaluated per texel exactly like the color pass:
		// nearest, no mips. Mip coverage discard flipped cutout
		// edges in motion.
		desc.mipLevels = 1;
		desc.generateMips = false;
		desc.tag = "advance_alpha_atlas";
		desc.initData.push_back(atlas.data());
		advanceAlphaAtlas_ = draw_->CreateTexture(desc);
		advanceAlphaAtlasW_ = atlasW;
		advanceAlphaAtlasH_ = atlasH;
		advanceAtlasKey_ = atlasKey;
		advanceAtlasRebuilds_++;
		if (!advanceAlphaAtlas_) {
			// Fall through to the opaque stand-in; alpha discard is
			// skipped this frame rather than sampling an unbound slot.
			needAtlas = false;
			advanceAlphaAtlasW_ = 0;
			advanceAlphaAtlasH_ = 0;
			advanceAtlasKey_ = 0;
		}
	}
	if (!needAtlas && (!advanceAlphaAtlas_ || advanceAlphaAtlasW_ != 1 || advanceAlphaAtlasH_ != 1)) {
		// 1x1 opaque stand-in so the replay shader always has sampler0.
		static const uint8_t white[4] = {255, 255, 255, 255};
		DoRelease(advanceAlphaAtlas_);
		Draw::TextureDesc desc{};
		desc.type = Draw::TextureType::LINEAR2D;
		desc.format = Draw::DataFormat::R8G8B8A8_UNORM;
		desc.width = 1;
		desc.height = 1;
		desc.depth = 1;
		desc.mipLevels = 1;
		desc.generateMips = false;
		desc.tag = "advance_alpha_white";
		desc.initData.push_back(white);
		advanceAlphaAtlas_ = draw_->CreateTexture(desc);
		advanceAlphaAtlasW_ = 1;
		advanceAlphaAtlasH_ = 1;
		advanceAtlasKey_ = 0;
	}
	const bool atlasOk = advanceAlphaAtlas_ != nullptr;
	const float opaqueU = needAtlas && atlasOk ? 0.5f / atlasW : 0.5f;
	const float opaqueV = needAtlas && atlasOk ? 0.5f / atlasH : 0.5f;
	const float clearU = needAtlas && atlasOk ? 1.5f / atlasW : 0.5f;

	// Upload only the dominant target's vertices, contiguously, so each
	// pass is a single Draw. This matters on Vulkan: thin3d's Draw copies
	// the entire bound vertex buffer into the push pool on every call, so
	// per-draw replay of a multi-MB buffer exhausts GPU memory in a frame.
	// Per-draw GE scissor is dropped in the process (full-screen scissor);
	// depth testing still resolves visibility.
	// Fast path: no alpha atlas and every draw on the dominant target
	// (the usual case) uploads the capture verts directly, no copy.
	auto isDominant = [&](const AdvanceCaptureDraw &draw) {
		return draw.framebufAddr == dominantAddr && draw.rtWidth == dominantRtW && draw.rtHeight == dominantRtH;
	};
	bool allDominant = true;
	for (const AdvanceCaptureDraw &draw : capture.draws) {
		if (!isDominant(draw)) {
			allDominant = false;
			break;
		}
	}
	const void *uploadData = nullptr;
	size_t uploadCount = 0;
	size_t uploadStride = compact ? sizeof(AdvanceCaptureVertexCompact) : sizeof(AdvanceCaptureVertex);
	auto buildReplay = [&](auto &srcVerts, auto &dstVerts) {
		dstVerts.clear();
		for (const AdvanceCaptureDraw &draw : capture.draws) {
			if (!isDominant(draw)) {
				continue;
			}
			const size_t start = std::min<size_t>(draw.start, srcVerts.size());
			const size_t count = std::min<size_t>(draw.count, srcVerts.size() - start);
			const size_t replayStart = dstVerts.size();
			dstVerts.insert(dstVerts.end(), srcVerts.begin() + start, srcVerts.begin() + start + count);
			if (!needAtlas || !atlasOk) {
				continue;  // 1x1 white atlas: any uv samples opaque.
			}
			// Remap uv into the alpha atlas (uv is otherwise unused by
			// the replay). Per-triangle: repeat-wrapped uv that crosses
			// an integer boundary inside the triangle can't be
			// represented by per-vertex remapping, so those triangles
			// stay opaque.
			for (size_t t = replayStart; t + 2 < dstVerts.size(); t += 3) {
				auto *tri = &dstVerts[t];
				if (draw.alphaTexIndex == -1 ||
						(draw.alphaTexIndex >= 0 && !atlasRects[draw.alphaTexIndex].placed)) {
					for (int i = 0; i < 3; i++) {
						tri[i].uv[0] = opaqueU;
						tri[i].uv[1] = opaqueV;
					}
					continue;
				}
				if (draw.alphaTexIndex == -2) {
					for (int i = 0; i < 3; i++) {
						tri[i].uv[0] = clearU;
						tri[i].uv[1] = opaqueV;
					}
					continue;
				}
				const auto &tex = capture.alphaTextures[draw.alphaTexIndex];
				const AtlasRect &rect = atlasRects[draw.alphaTexIndex];
				float us[3], vs[3];
				for (int i = 0; i < 3; i++) {
					us[i] = tri[i].uv[0];
					vs[i] = tri[i].uv[1];
				}
				// Representable iff no integer boundary lies strictly
				// inside the raw uv range: per-vertex fract() then
				// interpolates across the same mask texels the color
				// pass sampled. The old fract-span > 0.9 test also
				// rejected full-width cutout cards (uv 0.004..0.996,
				// the MHP2G quest flower/grass quads), forcing them
				// opaque in the G-buffer: solid rectangles in the
				// normal buffer and SSAO/SSR ghost quads, even though
				// the decoded mask was mostly discard. A span of
				// exactly 1 (0..1) is fine: atlas interpolation walks
				// the whole mask row, matching repeat sampling.
				auto crossesBoundary = [](float a, float b, float c) {
					const float lo = std::min({a, b, c});
					const float hi = std::max({a, b, c});
					return std::ceil(lo + 0.0001f) < hi - 0.0001f;
				};
				bool representable = true;
				if (!draw.alphaClampS && crossesBoundary(us[0], us[1], us[2])) {
					representable = false;
				}
				if (!draw.alphaClampT && crossesBoundary(vs[0], vs[1], vs[2])) {
					representable = false;
				}
				for (int i = 0; i < 3; i++) {
					if (!draw.alphaClampS) {
						us[i] -= std::floor(us[i]);
						// uv exactly on an integer (card edge at 1.0)
						// fracts to 0, which would sample the mask's
						// first texel instead of its last and stretch
						// the edge column across the quad. Keep the
						// endpoint at 1 when the range reaches it.
						if (us[i] == 0.0f && tri[i].uv[0] > 0.0f &&
								std::max({tri[0].uv[0], tri[1].uv[0], tri[2].uv[0]}) -
								std::min({tri[0].uv[0], tri[1].uv[0], tri[2].uv[0]}) > 0.5f) {
							us[i] = 1.0f;
						}
					}
					if (!draw.alphaClampT) {
						vs[i] -= std::floor(vs[i]);
						if (vs[i] == 0.0f && tri[i].uv[1] > 0.0f &&
								std::max({tri[0].uv[1], tri[1].uv[1], tri[2].uv[1]}) -
								std::min({tri[0].uv[1], tri[1].uv[1], tri[2].uv[1]}) > 0.5f) {
							vs[i] = 1.0f;
						}
					}
				}
				for (int i = 0; i < 3; i++) {
					if (!representable) {
						tri[i].uv[0] = opaqueU;
						tri[i].uv[1] = opaqueV;
					} else {
						const float u = std::max(0.0f, std::min(1.0f, us[i]));
						const float v = std::max(0.0f, std::min(1.0f, vs[i]));
						tri[i].uv[0] = (rect.x + 0.5f + u * (tex->width - 1)) / atlasW;
						tri[i].uv[1] = (rect.y + 0.5f + v * (tex->height - 1)) / atlasH;
					}
				}
			}
		}
		uploadData = dstVerts.data();
		uploadCount = dstVerts.size();
	};
	if (!needAtlas && allDominant) {
		if (compact) {
			uploadData = capture.vertsCompact.data();
			uploadCount = capture.vertsCompact.size();
		} else {
			uploadData = capture.verts.data();
			uploadCount = capture.verts.size();
		}
	} else if (compact) {
		buildReplay(capture.vertsCompact, advanceReplayVertsCompact_);
	} else {
		buildReplay(capture.verts, advanceReplayVerts_);
	}
	if ((uploadCount == 0 || capture.insideVerts == 0) && !(wantUIMask && !capture.uiVerts.empty())) {
		// Recorded geometry that never lands inside the clip volume
		// would replay as an all-clear buffer, which is worse than the
		// phase 2a display-depth fallback. Let the caller fall back.
		return false;
	}
	if (!advanceReplayLogged_) {
		advanceReplayLogged_ = true;
		INFO_LOG(Log::FrameBuf, "Advance G-buffer replay: %zu verts, %d draws, %dx%d",
			uploadCount, capture.recordedDraws, w, h);
	}
	const size_t bufferSize = uploadCount * uploadStride;
	// Vulkan Draw pushes the buffer's allocated size, not the used size,
	// so shrink an oversized retained buffer too.
	if (!advanceCaptureBuffer_ || advanceCaptureBufferSize_ < bufferSize || advanceCaptureBufferSize_ > bufferSize * 2) {
		DoRelease(advanceCaptureBuffer_);
		advanceCaptureBufferSize_ = bufferSize;
		advanceCaptureBuffer_ = draw_->CreateBuffer(bufferSize, Draw::BufferUsageFlag::DYNAMIC | Draw::BufferUsageFlag::VERTEXDATA);
		if (!advanceCaptureBuffer_) {
			return false;
		}
	}
	if (bufferSize > 0) {
		draw_->UpdateBuffer(advanceCaptureBuffer_, (const uint8_t *)uploadData, 0, bufferSize, Draw::UPDATE_DISCARD);
	}

	ShaderInfo dummy{};
	PostShaderUniforms uniforms;
	CalculatePostShaderUniforms(w, h, w, h, &dummy, &uniforms);
	// Clip z mapping: replay z is GE depth normalized to [0, w].
	// Backends with a [-w, w] clip range need it remapped; Vulkan,
	// D3D11 and OpenGL with clip control (GL_ARB/EXT_clip_control,
	// which PPSSPP enables whenever available) already clip to
	// [0, w]. Ask the backend instead of guessing from the shader
	// language: assuming GL always wants [-w, w] put the near clip
	// plane at GE depth 0.5 on clip-control drivers.
	const bool depthMinusOneToOne = draw_->GetShaderLanguageDesc().depthMinusOneToOne;
	uniforms.setting[1] = depthMinusOneToOne ? 2.0f : 1.0f;
	uniforms.setting[2] = depthMinusOneToOne ? -1.0f : 0.0f;

	struct Pass {
		Draw::Framebuffer *fbo;
		float mode;
		uint32_t clearColor;
		const char *tag;
		uint32_t need;
	};
	// Normal clears to vec4(0): sky/cubemap/background draws are not
	// captured (no depth write), so untouched texels have no physical
	// normal. Alpha 0 is the "no geometry" marker shaders test;
	// clearing to facing blue made dirlight relight the sky.
	const Pass passes[4] = {
		{ advanceDepthFramebuffer_, 0.0f, 0xFF00FFFF, "AdvanceGDepth", ADVANCE_NEED_DEPTH },
		{ advanceNormalFramebuffer_, 1.0f, 0x00000000, "AdvanceGNormal", ADVANCE_NEED_NORMAL },
		{ advanceMaterialFramebuffer_, 2.0f, 0x00000000, "AdvanceGMaterial", ADVANCE_NEED_MATERIAL },
		{ advanceVertexColorFramebuffer_, 3.0f, 0x00000000, "AdvanceGVColor", ADVANCE_NEED_VCOLOR },
	};
	Draw::Pipeline *pipeline = compact ? advanceGBufferPipelineCompact_ : advanceGBufferPipeline_;
	for (const Pass &pass : passes) {
		if (!(needs & pass.need) || !pass.fbo) {
			continue;
		}
		advancePassCount_++;
		uniforms.setting[0] = pass.mode;
		draw_->BindFramebufferAsRenderTarget(pass.fbo,
			{ Draw::RPAction::DONT_CARE, Draw::RPAction::DONT_CARE, Draw::RPAction::DONT_CARE, pass.clearColor, 1.0f, 0, pass.tag }, pass.tag);
		draw_->SetViewport(Draw::Viewport{0, 0, (float)w, (float)h, 0.0f, 1.0f});
		draw_->SetScissorRect(0, 0, w, h);
		// Bind the pipeline BEFORE clearing: it sets depth write on.
		// glClear of the depth buffer is masked by the depth write
		// mask, and the GE color pass routinely leaves it off (last
		// draw a depth-write-disabled overlay/HUD); the thin3d GL
		// queue runner does not restore it between passes. Clearing
		// first therefore silently kept the previous frame's replay
		// depth, and the current ground depth-failed against where
		// it was a frame ago: clear-purple patches that grew while
	// walking forward and healed standing still (LESS_EQUAL).
		// That was the village normal flicker, on phone and Linux.
		draw_->BindPipeline(pipeline);
		draw_->Clear(Draw::Aspect::COLOR_BIT | Draw::Aspect::DEPTH_BIT, pass.clearColor, 1.0f, 0);
		draw_->UpdateDynamicUniformBuffer(&uniforms, sizeof(uniforms));
		if (advanceAlphaAtlas_) {
			draw_->BindTexture(0, advanceAlphaAtlas_);
			draw_->BindSamplerStates(0, 1, &samplerNearest_);
		}
		draw_->BindVertexBuffer(advanceCaptureBuffer_, 0);
		draw_->SetScissorRect(0, 0, w, h);
		draw_->Draw((int)uploadCount, 0);
	}
	if (wantUIMask) {
		// ui_mask pass: replay through-mode UI draws as white on
		// black. No depth test ordering vs 3D: UI is drawn last
		// by the game, so coverage is simply where UI texels land
		// (alpha-atlas discard cuts transparent texels). Sky and
		// 3D geometry never enter uiVerts, so they stay 0.
		advancePassCount_++;
		std::vector<AdvanceCaptureVertexCompact> uiReplay = capture.uiVerts;
		if (needAtlas && atlasOk) {
			for (const AdvanceCaptureDraw &draw : capture.uiDraws) {
				const size_t start = std::min<size_t>(draw.start, uiReplay.size());
				const size_t count = std::min<size_t>(draw.count, uiReplay.size() - start);
				for (size_t t = start; t + 2 < start + count; t += 3) {
					auto *tri = &uiReplay[t];
					if (draw.alphaTexIndex == -1 || (draw.alphaTexIndex >= 0 && !atlasRects[draw.alphaTexIndex].placed)) {
						for (int i = 0; i < 3; i++) { tri[i].uv[0] = opaqueU; tri[i].uv[1] = opaqueV; }
						continue;
					}
					if (draw.alphaTexIndex == -2) {
						for (int i = 0; i < 3; i++) { tri[i].uv[0] = clearU; tri[i].uv[1] = opaqueV; }
						continue;
					}
					const auto &tex = capture.alphaTextures[draw.alphaTexIndex];
					const AtlasRect &rect = atlasRects[draw.alphaTexIndex];
					for (int i = 0; i < 3; i++) {
						float u = tri[i].uv[0], v = tri[i].uv[1];
						if (!draw.alphaClampS) u -= std::floor(u);
						if (!draw.alphaClampT) v -= std::floor(v);
						u = std::max(0.0f, std::min(1.0f, u));
						v = std::max(0.0f, std::min(1.0f, v));
						tri[i].uv[0] = (rect.x + 0.5f + u * (tex->width - 1)) / atlasW;
						tri[i].uv[1] = (rect.y + 0.5f + v * (tex->height - 1)) / atlasH;
					}
				}
			}
		}
		const size_t uiBufferSize = std::max<size_t>(uiReplay.size() * sizeof(AdvanceCaptureVertexCompact), 64);
		if (!advanceUIBuffer_ || advanceUIBufferSize_ < uiBufferSize || advanceUIBufferSize_ > uiBufferSize * 2) {
			DoRelease(advanceUIBuffer_);
			advanceUIBufferSize_ = uiBufferSize;
			advanceUIBuffer_ = draw_->CreateBuffer(uiBufferSize, Draw::BufferUsageFlag::DYNAMIC | Draw::BufferUsageFlag::VERTEXDATA);
		}
		uniforms.setting[0] = 4.0f;
		draw_->BindFramebufferAsRenderTarget(advanceUIMaskFramebuffer_,
			{ Draw::RPAction::DONT_CARE, Draw::RPAction::DONT_CARE, Draw::RPAction::DONT_CARE, 0xFF000000, 1.0f, 0, "AdvanceGUIMask" }, "AdvanceGUIMask");
		draw_->SetViewport(Draw::Viewport{0, 0, (float)w, (float)h, 0.0f, 1.0f});
		draw_->SetScissorRect(0, 0, w, h);
		draw_->BindPipeline(advanceGBufferPipelineCompact_);
		draw_->Clear(Draw::Aspect::COLOR_BIT | Draw::Aspect::DEPTH_BIT, 0xFF000000, 1.0f, 0);
		if (advanceUIBuffer_ && !uiReplay.empty()) {
			draw_->UpdateBuffer(advanceUIBuffer_, (const uint8_t *)uiReplay.data(), 0, uiReplay.size() * sizeof(AdvanceCaptureVertexCompact), Draw::UPDATE_DISCARD);
			draw_->UpdateDynamicUniformBuffer(&uniforms, sizeof(uniforms));
			if (advanceAlphaAtlas_) {
				draw_->BindTexture(0, advanceAlphaAtlas_);
				draw_->BindSamplerStates(0, 1, &samplerNearest_);
			}
			draw_->BindVertexBuffer(advanceUIBuffer_, 0);
			draw_->SetScissorRect(0, 0, w, h);
			draw_->Draw((int)uiReplay.size(), 0);
		}
	}
	draw_->SetScissorRect(0, 0, w, h);
	advanceGBufferValid_ = true;
	advanceBuffersValid_ = true;
	return true;
}

void PresentationCommon::PrepareAdvanceBuffers(int vertsOffset) {
	advanceBuffersValid_ = false;
	advanceGBufferValid_ = false;
	if (!advanceBuffersNeeded_) {
		advancePreparedFrameId_ = 0;
		return;
	}
	int srcW = 0, srcH = 0;
	if (srcFramebuffer_) {
		draw_->GetFramebufferDimensions(srcFramebuffer_, &srcW, &srcH);
	} else {
		srcW = renderWidth_;
		srcH = renderHeight_;
	}
	if (srcW <= 0 || srcH <= 0) {
		return;
	}
	// All advance buffers are full source resolution. The old
	// capture buffer scale (0.5x) upscaled the normal linearly,
	// shifting edges by a texel and fringing them; exact texel
	// alignment with the color frame is the point of the vertex
	// normal. Replay fill is one quad-sized pass; capture CPU
	// cost dominates regardless of buffer size.
	const int w = std::max(16, srcW);
	const int h = std::max(16, srcH);
	// Duplicate present of the same GE frame: the FBOs still hold
	// exactly this frame's buffers. Reuse them instead of
	// re-preparing from an empty/partial recording. Depth-only
	// chains (no capture) just re-run the quad pass; the depth
	// attachment it reads is the displayed frame's own.
	const uint64_t frameId = advanceCaptureNeeds_ != 0 ? AdvanceCapturePresentedFrameId() : 0;
	if (frameId != 0 && frameId == advancePreparedFrameId_ && w == advancePreparedWidth_ &&
			h == advancePreparedHeight_ && advanceNeeds_ == advancePreparedNeeds_) {
		advanceBuffersValid_ = advancePreparedValid_;
		advanceGBufferValid_ = advancePreparedGBufferValid_;
		return;
	}
	PrepareAdvanceBuffersImpl(vertsOffset, w, h);
	advancePreparedFrameId_ = frameId;
	advancePreparedWidth_ = w;
	advancePreparedHeight_ = h;
	advancePreparedNeeds_ = advanceNeeds_;
	advancePreparedValid_ = advanceBuffersValid_;
	advancePreparedGBufferValid_ = advanceGBufferValid_;
}

void PresentationCommon::PrepareAdvanceBuffersImpl(int vertsOffset, int w, int h) {
	// The advance FBOs were bound as sampler3..7 by the previous
	// present's post pass. Rendering into a framebuffer whose color
	// texture is still bound as a sampler is a feedback loop
	// (undefined in GL/Vulkan), so unbind before any advance pass
	// renders into them; the post pass rebinds them afterwards.
	for (int slot = 3; slot <= 7; slot++) {
		draw_->BindTexture(slot, nullptr);
	}
	const bool needDepth = (advanceNeeds_ & ADVANCE_NEED_DEPTH) != 0;
	const bool needNormal = (advanceNeeds_ & ADVANCE_NEED_NORMAL) != 0;
	const bool captureDepth = advanceCaptureMode_ && (advanceCaptureNeeds_ & ADVANCE_NEED_DEPTH) != 0;

	// Allocate every target the chain samples, once, shared by the
	// capture replay and the presentation depth pass. All buffers
	// are full source resolution so texels line up exactly with
	// the color frame: a half-res normal upscaled linearly shifts
	// edges and fringes them, which is the emboss look the vertex
	// normal exists to avoid. Capture targets carry a depth
	// attachment for replay occlusion; the presentation depth
	// target does not need one.
	if (w != advanceBufferWidth_ || h != advanceBufferHeight_ ||
			advanceAllocatedNeeds_ != advanceNeeds_ ||
			advanceAllocatedCaptureDepth_ != captureDepth) {
		DoRelease(advanceDepthFramebuffer_);
		DoRelease(advanceNormalFramebuffer_);
		DoRelease(advanceMaterialFramebuffer_);
		DoRelease(advanceVertexColorFramebuffer_);
	DoRelease(advanceUIMaskFramebuffer_);
		if (needDepth || (needNormal && advanceCaptureNeeds_ == 0)) {
			advanceDepthFramebuffer_ = draw_->CreateFramebuffer({ w, h, 1, 1, 0, captureDepth, "advance_depth" });
		}
		if (needNormal) {
			advanceNormalFramebuffer_ = draw_->CreateFramebuffer({ w, h, 1, 1, 0, true, "advance_normal" });
		}
		if (advanceNeeds_ & ADVANCE_NEED_MATERIAL) {
			advanceMaterialFramebuffer_ = draw_->CreateFramebuffer({ w, h, 1, 1, 0, true, "advance_material" });
		}
		if (advanceNeeds_ & ADVANCE_NEED_VCOLOR) {
			advanceVertexColorFramebuffer_ = draw_->CreateFramebuffer({ w, h, 1, 1, 0, true, "advance_vcolor" });
		}
		if (advanceNeeds_ & ADVANCE_NEED_UIMASK) {
			advanceUIMaskFramebuffer_ = draw_->CreateFramebuffer({ w, h, 1, 1, 0, true, "advance_uimask" });
		}
		advanceBufferWidth_ = w;
		advanceBufferHeight_ = h;
		advanceAllocatedNeeds_ = advanceNeeds_;
		advanceAllocatedCaptureDepth_ = captureDepth;
		if ((needDepth && !advanceDepthFramebuffer_) ||
				(needNormal && !advanceNormalFramebuffer_) ||
				((advanceNeeds_ & ADVANCE_NEED_MATERIAL) && !advanceMaterialFramebuffer_) ||
				((advanceNeeds_ & ADVANCE_NEED_VCOLOR) && !advanceVertexColorFramebuffer_) ||
				((advanceNeeds_ & ADVANCE_NEED_UIMASK) && !advanceUIMaskFramebuffer_)) {
			ERROR_LOG(Log::FrameBuf, "Failed to allocate Advance buffers %dx%d", w, h);
			advanceAllocatedNeeds_ = 0;
			return;
		}
	}

	// Capture replay fills normal/material/vertex-color (and depth
	// only in the experimental forced-capture mode) from the
	// physical GE vertex geometry.
	bool gbufferOk = false;
	if (advanceCaptureNeeds_ != 0) {
		// Copy the presented snapshot out under its lock: replay
		// below iterates these vectors on the render thread while
		// the CPU thread flips/clears/records the next frame.
		const AdvanceCaptureFrame capture = AdvanceCaptureSnapshot();
		const double replayStart = time_now_d();
		gbufferOk = PrepareAdvanceGBuffer(w, h, capture);
		advanceReplayMs_ = (time_now_d() - replayStart) * 1000.0;
		if ((advanceLogCounter_++ % 120) == 0) {
			const double captureMs = capture.captureTicks * fast_ticks_to_nanos() / 1000000.0;
			INFO_LOG(Log::FrameBuf, "Advance buffers: mode=%s gbuffer=%d recorded=%d skipped=%d (through/clear=%d nodepth=%d blended=%d) verts=%zu inside=%d camhack=%d nonormal=%d facenrm=%d alphadraws=%d alphatex=%zu alphaskip=%d dominant=%08x needs=%u captureNeeds=%u passes=%d buf=%dx%d capture_ms=%.2f replay_ms=%.2f alphacache=%d/%d atlasrebuilds=%d overflow=%d frameid=%llu culled=%d extended=%d colormask=%d behind=%d uidraws=%d uiverts=%zu",
				captureDepth ? "capture-depth" : "hybrid", gbufferOk ? 1 : 0,
				capture.recordedDraws, capture.skippedDraws,
				capture.skippedThroughOrClear, capture.skippedNoDepth, capture.skippedBlended,
				capture.vertCount(), capture.insideVerts,
				capture.cameraHack ? 1 : 0, capture.noNormalVerts, capture.faceNormalTris,
				capture.alphaDraws, capture.alphaTextures.size(), capture.alphaSkipped,
				capture.empty() ? 0 : capture.DominantFramebufAddr(),
				advanceNeeds_, advanceCaptureNeeds_, advancePassCount_, w, h,
				captureMs, advanceReplayMs_,
				capture.alphaCacheHits, capture.alphaCacheMisses, advanceAtlasRebuilds_,
				capture.overflowed ? 1 : 0, (unsigned long long)capture.frameId,
				capture.culledTris, capture.extendedPrims, capture.skippedColorMask, capture.behindTris, capture.uiRecordedDraws, capture.uiVerts.size());
		}
		if (captureDepth && gbufferOk) {
			return;  // Experimental mode: capture filled everything.
		}
	} else if ((advanceLogCounter_++ % 120) == 0) {
		float trackedNear = 0.0f, trackedFar = 0.0f;
		const bool tracked = AdvanceGetTrackedNearFar(&trackedNear, &trackedFar);
		INFO_LOG(Log::FrameBuf, "Advance buffers: mode=presentation needs=%u buf=%dx%d near=%.3f far=%.3f tracked=%d",
			advanceNeeds_, w, h, tracked ? trackedNear : 1.0f, tracked ? trackedFar : 100.0f, tracked ? 1 : 0);
	}

	// Depth: presentation depth attachment, exactly as before.
	// Also runs when capture produced no normal, so the fallback
	// reconstruction below has a depth buffer to read.
	const bool fallbackNormal = needNormal && !gbufferOk;
	if (!needDepth && !fallbackNormal) {
		return;
	}
	if (!srcFramebuffer_) {
		// Texture source (software rendering / video): no depth attachment.
		return;
	}
	if (!advanceDepthPipeline_ || (fallbackNormal && !advanceNormalPipeline_)) {
		return;
	}
	if (!advanceDepthFramebuffer_) {
		// Allocated only when depth is sampled or capture is off;
		// a capture chain that suddenly needs the fallback gets it
		// here. (Allocation signature above covers the common case
		// because captureNeeds==0 is part of the needs signature
		// only through advanceNeeds_; be safe and allocate lazily.)
		advanceDepthFramebuffer_ = draw_->CreateFramebuffer({ w, h, 1, 1, 0, false, "advance_depth" });
		if (!advanceDepthFramebuffer_) {
			return;
		}
	}

	// Dummy info: the built-in passes only read u_texelDelta/u_depthParams.
	ShaderInfo dummy{};
	PostShaderUniforms uniforms;
	CalculatePostShaderUniforms(w, h, w, h, &dummy, &uniforms);

	Draw::Viewport viewport{0, 0, (float)w, (float)h, 0.0f, 1.0f};

	// Pass 1: source depth attachment -> linearized depth texture.
	draw_->BindFramebufferAsRenderTarget(advanceDepthFramebuffer_, {Draw::RPAction::CLEAR, Draw::RPAction::DONT_CARE, Draw::RPAction::DONT_CARE}, "AdvanceDepth");
	draw_->SetViewport(viewport);
	draw_->SetScissorRect(0, 0, w, h);
	draw_->BindFramebufferAsTexture(srcFramebuffer_, 0, Draw::Aspect::DEPTH_BIT, 0);
	draw_->BindSamplerStates(0, 1, &samplerNearest_);
	draw_->BindPipeline(advanceDepthPipeline_);
	draw_->UpdateDynamicUniformBuffer(&uniforms, sizeof(uniforms));
	draw_->BindVertexBuffer(vdata_, vertsOffset);
	draw_->Draw(4, 0);
	advanceBuffersValid_ = true;

	if (!fallbackNormal) {
		return;
	}
	// Fallback only (capture empty/failed): linearized depth ->
	// screen-space normal. The normal buffer normally comes from
	// capture replay above; reconstruction is the emboss-looking
	// approximation and must not replace the vertex normal.
	draw_->BindFramebufferAsRenderTarget(advanceNormalFramebuffer_, {Draw::RPAction::CLEAR, Draw::RPAction::DONT_CARE, Draw::RPAction::DONT_CARE}, "AdvanceNormal");
	draw_->SetViewport(viewport);
	draw_->SetScissorRect(0, 0, w, h);
	draw_->BindFramebufferAsTexture(advanceDepthFramebuffer_, 0, Draw::Aspect::COLOR_BIT, 0);
	// Nearest: the packed alpha fraction must decode per texel;
	// linear filtering interpolates across fraction wrap points
	// and stripes the normal.
	draw_->BindSamplerStates(0, 1, &samplerNearest_);
	draw_->BindPipeline(advanceNormalPipeline_);
	draw_->UpdateDynamicUniformBuffer(&uniforms, sizeof(uniforms));
	draw_->BindVertexBuffer(vdata_, vertsOffset);
	draw_->Draw(4, 0);
}

void PresentationCommon::BindAdvanceSamplers(const ShaderInfo *shaderInfo, Draw::SamplerState *sampler) {
	if (!ShaderNeedsAdvanceBuffers(shaderInfo)) {
		return;
	}
	// Bind only the passes that were actually replayed; everything
	// else gets the source color placeholder so shaders still sample
	// something defined. Normal and ui_mask are the exceptions:
	// their "nothing here" value is 0, so they bind a transparent
	// black texel instead (normal alpha 0 = no geometry/sky).
	auto bindTransparent = [&](int slot) {
		if (!advanceBlackTexture_) {
			static const uint8_t transparent[4] = {0, 0, 0, 0};
			Draw::TextureDesc desc{};
			desc.type = Draw::TextureType::LINEAR2D;
			desc.format = Draw::DataFormat::R8G8B8A8_UNORM;
			desc.width = 1;
			desc.height = 1;
			desc.depth = 1;
			desc.mipLevels = 1;
			desc.generateMips = false;
			desc.tag = "advance_transparent";
			desc.initData.push_back(transparent);
			advanceBlackTexture_ = draw_->CreateTexture(desc);
		}
		if (advanceBlackTexture_) {
			draw_->BindTexture(slot, advanceBlackTexture_);
		} else {
			BindSource(slot, false);
		}
	};
	const bool captureDepth = advanceCaptureMode_ && (advanceCaptureNeeds_ & ADVANCE_NEED_DEPTH) != 0;
	if (((captureDepth ? advanceGBufferValid_ : advanceBuffersValid_)) && (advanceNeeds_ & ADVANCE_NEED_DEPTH) && advanceDepthFramebuffer_) {
		draw_->BindFramebufferAsTexture(advanceDepthFramebuffer_, 3, Draw::Aspect::COLOR_BIT, 0);
	} else {
		BindSource(3, false);
	}
	if ((advanceGBufferValid_ || advanceBuffersValid_) && (advanceNeeds_ & ADVANCE_NEED_NORMAL) && advanceNormalFramebuffer_) {
		draw_->BindFramebufferAsTexture(advanceNormalFramebuffer_, 4, Draw::Aspect::COLOR_BIT, 0);
	} else {
		bindTransparent(4);
	}
	if (advanceGBufferValid_ && (advanceNeeds_ & ADVANCE_NEED_MATERIAL) && advanceMaterialFramebuffer_) {
		draw_->BindFramebufferAsTexture(advanceMaterialFramebuffer_, 5, Draw::Aspect::COLOR_BIT, 0);
	} else {
		BindSource(5, false);
	}
	if (advanceGBufferValid_ && (advanceNeeds_ & ADVANCE_NEED_VCOLOR) && advanceVertexColorFramebuffer_) {
		draw_->BindFramebufferAsTexture(advanceVertexColorFramebuffer_, 6, Draw::Aspect::COLOR_BIT, 0);
	} else {
		BindSource(6, false);
	}
	// All buffers are full source resolution and sampled nearest:
	// linear interpolation across a silhouette blends two surfaces'
	// normals into a chromatic fringe shifted off the edge (the
	// emboss look), and invents mid-depth halos that swim.
	(void)sampler;
	draw_->BindSamplerStates(3, 1, &samplerNearest_);
	draw_->BindSamplerStates(4, 1, &samplerNearest_);
	draw_->BindSamplerStates(5, 1, &samplerNearest_);
	if (advanceGBufferValid_ && (advanceNeeds_ & ADVANCE_NEED_UIMASK) && advanceUIMaskFramebuffer_) {
		draw_->BindFramebufferAsTexture(advanceUIMaskFramebuffer_, 7, Draw::Aspect::COLOR_BIT, 0);
	} else {
		// No UI captured: mask must read 0 everywhere.
		bindTransparent(7);
	}
	draw_->BindSamplerStates(6, 1, &samplerNearest_);
	draw_->BindSamplerStates(7, 1, &samplerNearest_);
}

void PresentationCommon::UpdateUniforms(bool hasVideo) {
	hasVideo_ = hasVideo;
}

void PresentationCommon::RunPostshaderPasses(const DisplayLayoutConfig &config, OutputFlags flags, int uvRotation, float u0, float v0, float u1, float v1) {
	draw_->Invalidate(InvalidationFlags::CACHED_RENDER_STATE);

	postShaderOutput_ = nullptr;
	outputFlags_ = flags;

	// TODO: If shader objects have been created by now, we might have received errors.
	// GLES can have the shader fail later, shader->failed / shader->error.
	// This should auto-disable usePostShader_ and call ShowPostShaderError().

	bool useNearest = flags & OutputFlags::NEAREST;
	bool useStereo = gstate_c.Use(GPU_USE_SIMPLE_STEREO_PERSPECTIVE) && stereoPipeline_ != nullptr;  // TODO: Also check that the backend has support for it.
	// Post shaders output one layer, which would show the left eye's view to both.
	const bool vrStereo = UseVRStereoSource();

	const bool usePostShader = usePostShader_ && !useStereo && !vrStereo && !(flags & (OutputFlags::RB_SWIZZLE | OutputFlags::NO_POST_SHADER));
	const bool isFinalAtOutputResolution = usePostShader && postShaderFramebuffers_.size() < postShaderPipelines_.size();
	int lastWidth = srcWidth_;
	int lastHeight = srcHeight_;

	const OutputParams output = GetOutput();
	int pixelWidth = output.pixelWidth;
	int pixelHeight = output.pixelHeight;

	// These are the output coordinates.
	FRect frame = GetScreenFrame(config.bIgnoreScreenInsets, output);
	// Note: In cardboard mode, we halve the width here to compensate
	// for splitting the window in half, while still reusing normal centering.
	if (UseCardboard(config)) {
		frame.w /= 2.0;
		pixelWidth /= 2;
	}
	CalculateDisplayOutputRect(config, &rc_, 480.0f, 272.0f, frame, uvRotation, output.orientation);
	if (flags & OutputFlags::NATIVE_SIZE) {
		// Top-left, or bottom-left in a flipped (OpenGL) backbuffer.
		rc_.w = (u1 - u0) * srcWidth_;
		rc_.h = (v1 - v0) * srcHeight_;
		rc_.x = 0.0f;
		rc_.y = (flags & OutputFlags::BACKBUFFER_FLIPPED) ? pixelHeight - rc_.h : 0.0f;
	}

	if (!srcTexture_ && !srcFramebuffer_) {
		// Presenting blank, no need to run post shaders. But we did compute the output rect.
		return;
	}

	// To make buffer updates easier, we use one array of verts.
	int postVertsOffset = (int)sizeof(Vertex) * 4;

	float finalU0 = u0, finalU1 = u1, finalV0 = v0, finalV1 = v1;

	if (usePostShader && !(isFinalAtOutputResolution && postShaderPipelines_.size() == 1)) {
		// The final blit will thus use the full texture.
		finalU0 = 0.0f;
		finalV0 = 0.0f;
		finalU1 = 1.0f;
		finalV1 = 1.0f;
	}

	// Our vertex buffer is split into three parts, with four vertices each:
	// 0-3: The final blit vertices (needs to handle cropping the input ONLY if post-processing is not enabled)
	// 4-7: Post-processing, other passes
	// 8-11: Post-processing, first pass (needs to handle cropping the input image, if wrong dimensions)
	Vertex verts[12] = {
		{ rc_.x, rc_.y, 0, finalU0, finalV0, 0xFFFFFFFF }, // TL
		{ rc_.x + rc_.w, rc_.y, 0, finalU1, finalV0, 0xFFFFFFFF }, // TR
		{ rc_.x, rc_.y + rc_.h, 0, finalU0, finalV1, 0xFFFFFFFF }, // BL
		{ rc_.x + rc_.w, rc_.y + rc_.h, 0, finalU1, finalV1, 0xFFFFFFFF }, // BR
	};

	// Rescale X, Y to normalized coordinate system.
	float invDestW = 2.0f / pixelWidth;
	float invDestH = 2.0f / pixelHeight;
	for (int i = 0; i < 4; i++) {
		verts[i].x = verts[i].x * invDestW - 1.0f;
		verts[i].y = verts[i].y * invDestH - 1.0f;
	}

	if (uvRotation != ROTATION_LOCKED_HORIZONTAL) {
		struct {
			float u;
			float v;
		} temp[4];
		int rotation = 0;
		// Vertical and Vertical180 needed swapping after we changed the coordinate system.
		switch (uvRotation) {
		case ROTATION_LOCKED_HORIZONTAL180: rotation = 2; break;
		case ROTATION_LOCKED_VERTICAL: rotation = 3; break;
		case ROTATION_LOCKED_VERTICAL180: rotation = 1; break;
		}

		// If we flipped, we rotate the other way.
		if ((flags & OutputFlags::BACKBUFFER_FLIPPED)) {
			if ((rotation & 1) != 0)
				rotation ^= 2;
		}

		static int rotLookup[4] = {0, 1, 3, 2};

		for (int i = 0; i < 4; i++) {
			int otherI = rotLookup[(rotLookup[i] + rotation) & 3];
			temp[i].u = verts[otherI].u;
			temp[i].v = verts[otherI].v;
		}
		for (int i = 0; i < 4; i++) {
			verts[i].u = temp[i].u;
			verts[i].v = temp[i].v;
		}
	}

#ifdef __LIBRETRO__
	for (int i = 0; i < 4; ++i) {
		vrUV_[i][0] = verts[i].u;
		vrUV_[i][1] = verts[i].v;
	}
#endif
	if (isFinalAtOutputResolution || useStereo) {
		// In this mode, we ignore the output's rotation matrix. Apply manually.
		if (output.rotation != DisplayRotation::ROTATE_0) {
			for (int i = 0; i < 4; i++) {
				Lin::Vec3 v(verts[i].x, verts[i].y, verts[i].z);
				// Backwards notation, should fix that...
				v = v * output.rotMatrix;
				verts[i].x = v.x;
				verts[i].y = v.y;
			}
		}
	}

	if (flags & OutputFlags::PILLARBOX) {
		for (int i = 0; i < 4; i++) {
			// Looks about right.
			verts[i].x *= 0.75f;
		}
	}

	// Finally, we compensate the y vertex positions for the backbuffer for any flipping.
	if (flags & OutputFlags::BACKBUFFER_FLIPPED) {
		for (int i = 0; i < 4; i++) {
			verts[i].y = -verts[i].y;
		}
	}

	// Grab the previous framebuffer early so we can change previousIndex_ when we want.
	Draw::Framebuffer *previousFramebuffer = previousFramebuffers_.empty() ? nullptr : previousFramebuffers_[previousIndex_];

	const auto performShaderPass = [&](const ShaderInfo *shaderInfo, Draw::Framebuffer *postShaderFramebuffer, Draw::Pipeline *postShaderPipeline, int vertsOffset) {
		if (postShaderOutput_) {
			draw_->BindFramebufferAsTexture(postShaderOutput_, 0, Draw::Aspect::COLOR_BIT, 0);
		} else {
			BindSource(0, false);
		}
		BindSource(1, false);
		if (shaderInfo->usePreviousFrame)
			draw_->BindFramebufferAsTexture(previousFramebuffer, 2, Draw::Aspect::COLOR_BIT, 0);

		int nextWidth, nextHeight;
		draw_->GetFramebufferDimensions(postShaderFramebuffer, &nextWidth, &nextHeight);
		Draw::Viewport viewport{0, 0, (float)nextWidth, (float)nextHeight, 0.0f, 1.0f};
		draw_->SetViewport(viewport);
		draw_->SetScissorRect(0, 0, nextWidth, nextHeight);

		PostShaderUniforms uniforms;
		CalculatePostShaderUniforms(lastWidth, lastHeight, nextWidth, nextHeight, shaderInfo, &uniforms);

		draw_->BindPipeline(postShaderPipeline);
		draw_->UpdateDynamicUniformBuffer(&uniforms, sizeof(uniforms));

		Draw::SamplerState *sampler = useNearest || shaderInfo->isUpscalingFilter ? samplerNearest_ : samplerLinear_;
		draw_->BindSamplerStates(0, 1, &sampler);
		draw_->BindSamplerStates(1, 1, &sampler);
		if (shaderInfo->usePreviousFrame)
			draw_->BindSamplerStates(2, 1, &sampler);
		BindAdvanceSamplers(shaderInfo, sampler);

		draw_->BindVertexBuffer(vdata_, vertsOffset);
		draw_->Draw(4, 0);

		postShaderOutput_ = postShaderFramebuffer;
		lastWidth = nextWidth;
		lastHeight = nextHeight;
	};

	if (usePostShader) {
		// When we render to temp framebuffers during post, we switch position, not UV.
		float y0 = -1.0f;
		float y1 = 1.0f;
		verts[4] = {-1.0f, y0, 0.0f, 0.0f, 0.0f, 0xFFFFFFFF}; // TL
		verts[5] = {1.0f, y0, 0.0f, 1.0f, 0.0f, 0xFFFFFFFF}; // TR
		verts[6] = {-1.0f, y1, 0.0f, 0.0f, 1.0f, 0xFFFFFFFF}; // BL
		verts[7] = {1.0f, y1, 0.0f, 1.0f, 1.0f, 0xFFFFFFFF}; // BR

		// Now, adjust for the desired input rectangle.
		verts[8] = {-1.0f, y0, 0.0f, u0, v0, 0xFFFFFFFF}; // TL
		verts[9] = {1.0f, y0, 0.0f, u1, v0, 0xFFFFFFFF}; // TR
		verts[10] = {-1.0f, y1, 0.0f, u0, v1, 0xFFFFFFFF}; // BL
		verts[11] = {1.0f, y1, 0.0f, u1, v1, 0xFFFFFFFF}; // BR

		draw_->UpdateBuffer(vdata_, (const uint8_t *)verts, 0, sizeof(verts), Draw::UPDATE_DISCARD);

		// Advance depth/normal buffers, full-UV quad (verts 4-7) so they
		// line up with sampler1 under the first pass's cropped UVs.
		PrepareAdvanceBuffers((int)sizeof(Vertex) * 4);

		for (size_t i = 0; i < postShaderFramebuffers_.size(); ++i) {
			Draw::Pipeline *postShaderPipeline = postShaderPipelines_[i];
			const ShaderInfo *shaderInfo = &postShaderInfo_[i];
			Draw::Framebuffer *postShaderFramebuffer = postShaderFramebuffers_[i];
			if (!isFinalAtOutputResolution && i == postShaderFramebuffers_.size() - 1 && !previousFramebuffers_.empty()) {
				// This is the last pass and we're going direct to the backbuffer after this.
				// Redirect output to a separate framebuffer to keep the previous frame.
				previousIndex_++;
				if (previousIndex_ >= (int)previousFramebuffers_.size())
					previousIndex_ = 0;
				postShaderFramebuffer = previousFramebuffers_[previousIndex_];
			}

			draw_->BindFramebufferAsRenderTarget(postShaderFramebuffer, {Draw::RPAction::DONT_CARE, Draw::RPAction::DONT_CARE, Draw::RPAction::DONT_CARE}, "PostShader");

			// Pick vertices 8-11 for the first pass.
			int vertOffset = i == 0 ? (int)sizeof(Vertex) * 8 : (int)sizeof(Vertex) * 4;
			performShaderPass(shaderInfo, postShaderFramebuffer, postShaderPipeline, vertOffset);
		}

		if (isFinalAtOutputResolution && postShaderInfo_.back().isUpscalingFilter) {
			useNearest = true;
			// CopyToOutput runs the final pass, and picks its sampler from these.
			outputFlags_ |= OutputFlags::NEAREST;
		}
	} else {
		// Only need to update the first four verts, the rest are unused.
		draw_->UpdateBuffer(vdata_, (const uint8_t *)verts, 0, postVertsOffset, Draw::UPDATE_DISCARD);
	}

	// If we need to save the previous frame, we have to save any final pass in a framebuffer.
	if (isFinalAtOutputResolution && !previousFramebuffers_.empty()) {
		Draw::Pipeline *postShaderPipeline = postShaderPipelines_.back();
		const ShaderInfo *shaderInfo = &postShaderInfo_.back();

		// Pick the next to render to.
		previousIndex_++;
		if (previousIndex_ >= (int)previousFramebuffers_.size())
			previousIndex_ = 0;
		Draw::Framebuffer *postShaderFramebuffer = previousFramebuffers_[previousIndex_];

		draw_->BindFramebufferAsRenderTarget(postShaderFramebuffer, {Draw::RPAction::CLEAR, Draw::RPAction::DONT_CARE, Draw::RPAction::DONT_CARE}, "InterFrameBlit");
		performShaderPass(shaderInfo, postShaderFramebuffer, postShaderPipeline, postVertsOffset);
	}
}

// Uploads the active overlay image if it changed. Returns false if there's nothing to draw.
bool PresentationCommon::PrepareOverlayTexture(const OverlayLayout &layout) {
	if (overlayTexture_ && overlayGeneration_ == layout.generation)
		return true;

	DoRelease(overlayTexture_);
	overlayGeneration_ = layout.generation;

	std::shared_ptr<const OverlayImage> image = GetOverlayImage(layout.generation);
	if (!image || image->width <= 0 || image->height <= 0) {
		// Changed under us, we'll get it next frame. Retry then.
		overlayGeneration_ = 0xFFFFFFFF;
		return false;
	}

	Draw::TextureDesc desc{};
	desc.type = Draw::TextureType::LINEAR2D;
	desc.format = Draw::DataFormat::R8G8B8A8_UNORM;
	desc.width = image->width;
	desc.height = image->height;
	desc.depth = 1;
	desc.mipLevels = 1;
	desc.generateMips = false;
	desc.tag = "overlay";
	desc.initData.push_back(image->rgba.data());
	overlayTexture_ = draw_->CreateTexture(desc);
	if (!overlayTexture_) {
		ERROR_LOG(Log::G3D, "Failed to create overlay texture (%dx%d)", image->width, image->height);
		return false;
	}
	return true;
}

void PresentationCommon::DrawOverlay(const OverlayLayout &layout, const OutputParams &output) {
	const float x0 = layout.overlayX, y0 = layout.overlayY;
	const float x1 = x0 + layout.overlayW, y1 = y0 + layout.overlayH;
	Vertex verts[4] = {
		{ x0, y0, 0, 0.0f, 0.0f, 0xFFFFFFFF }, // TL
		{ x1, y0, 0, 1.0f, 0.0f, 0xFFFFFFFF }, // TR
		{ x0, y1, 0, 0.0f, 1.0f, 0xFFFFFFFF }, // BL
		{ x1, y1, 0, 1.0f, 1.0f, 0xFFFFFFFF }, // BR
	};
	// Same transform as the game quad, see RunPostshaderPasses.
	const bool flipped = draw_->GetDeviceCaps().coordConvention == CoordConvention::OpenGL;
	const float invDestW = 2.0f / output.pixelWidth;
	const float invDestH = 2.0f / output.pixelHeight;
	for (auto &v : verts) {
		v.x = v.x * invDestW - 1.0f;
		v.y = v.y * invDestH - 1.0f;
		if (flipped)
			v.y = -v.y;
	}
	draw_->UpdateBuffer(overlayVdata_, (const uint8_t *)verts, 0, sizeof(verts), Draw::UPDATE_DISCARD);

	draw_->BindPipeline(texColorBlend_);
	Draw::VsTexColUB ub{};
	memcpy(ub.WorldViewProj, output.rotMatrix.m, sizeof(float) * 16);
	draw_->UpdateDynamicUniformBuffer(&ub, sizeof(ub));
	draw_->BindTexture(0, overlayTexture_);
	draw_->BindSamplerStates(0, 1, &samplerLinear_);
	draw_->BindVertexBuffer(overlayVdata_, 0);

	Draw::Viewport viewport{ 0.0f, 0.0f, (float)output.pixelWidth, (float)output.pixelHeight, 0.0f, 1.0f };
	draw_->SetViewport(viewport);
	draw_->SetScissorRect(0, 0, output.pixelWidth, output.pixelHeight);
	draw_->Draw(4, 0);
}

#ifdef __LIBRETRO__
void PresentationCommon::CopyToLibretroVR() {
	if (!srcFramebuffer_ && !srcTexture_) {
		presentedThisFrame_ = true;
		return;
	}

	const int width = PSP_CoreParameter().pixelWidth;
	const int height = PSP_CoreParameter().pixelHeight;
	const bool cylinder = Libretro::VRCanvasActive();
	const int mode = (cylinder ? 2 : 0) + (srcFramebuffer_ && srcFramebuffer_->Layers() > 1 ? 1 : 0);

	if (vrPresentationMode_ != mode) {
		INFO_LOG(Log::G3D, "Libretro Vulkan VR: %s, %d source layer(s), %dx%d per eye",
			cylinder ? "tracked cylinder" : "stereo screen", srcFramebuffer_ ? srcFramebuffer_->Layers() : 1, width, height);
		vrPresentationMode_ = mode;
	}

	std::vector<Vertex> vertices;
	if (cylinder) {
		constexpr int segments = 64;
		constexpr float pi = 3.14159265358979323846f;
		const float canvasHeight = pi / Libretro::VRCanvasAspect();
		const float distance = g_Config.fCanvas3DDistance / 4.0f - 1.0f;

		for (int i = 0; i <= segments; ++i) {
			const float u = (float)i / segments;
			const float angle = (u - 0.5f) * pi;

			for (int row = 0; row < 2; ++row) {
				const float *left = vrUV_[row * 2];
				const float *right = vrUV_[row * 2 + 1];
				vertices.push_back({2.0f * sinf(angle), (1 - row * 2) * canvasHeight,
					-2.0f * cosf(angle) - distance,
					left[0] + u * (right[0] - left[0]), left[1] + u * (right[1] - left[1]), 0xFFFFFFFF});
			}
		}
	}

	draw_->BindPipeline((outputFlags_ & OutputFlags::RB_SWIZZLE) ? texColorRBSwizzle_ : texColor_);
	Draw::SamplerState *sampler = (outputFlags_ & OutputFlags::NEAREST) ? samplerNearest_ : samplerLinear_;
	draw_->BindSamplerStates(0, 1, &sampler);

	for (int eye = 0; eye < 2; ++eye) {
		if (srcFramebuffer_) {
			draw_->BindFramebufferAsTexture(srcFramebuffer_, 0, Draw::Aspect::COLOR_BIT,
				srcFramebuffer_->Layers() > 1 ? eye : 0);
		} else {
			draw_->BindTexture(0, srcTexture_);
		}

		Draw::VsTexColUB ub{};
		if (cylinder) {
			Libretro::GetVRCanvasMatrix(eye, ub.WorldViewProj);
			// OpenGL clip coordinates to Vulkan (Y down, depth 0..1).
			for (int col = 0; col < 4; ++col) {
				ub.WorldViewProj[col * 4 + 1] *= -1.0f;
				ub.WorldViewProj[col * 4 + 2] = (ub.WorldViewProj[col * 4 + 2] + ub.WorldViewProj[col * 4 + 3]) * 0.5f;
			}
		} else {
			const OutputParams output = GetOutput();
			memcpy(ub.WorldViewProj, output.rotMatrix.m, sizeof(ub.WorldViewProj));
		}

		draw_->UpdateDynamicUniformBuffer(&ub, sizeof(ub));
		draw_->SetViewport({(float)(eye * width), 0.0f, (float)width, (float)height, 0.0f, 1.0f});
		draw_->SetScissorRect(eye * width, 0, width, height);

		if (cylinder) {
			draw_->DrawUP(vertices.data(), (int)vertices.size());
		} else {
			draw_->BindVertexBuffer(vdata_, 0);
			draw_->Draw(4, 0);
		}
	}

	DoRelease(srcFramebuffer_);
	DoRelease(srcTexture_);
	draw_->Invalidate(InvalidationFlags::CACHED_RENDER_STATE);

	presentedThisFrame_ = true;
}
#endif

void PresentationCommon::CopyToOutput(const DisplayLayoutConfig &config) {
#ifdef __LIBRETRO__
	if (lang_ == GLSL_VULKAN && Libretro::VRActive()) {
		CopyToLibretroVR();
		return;
	}
	vrPresentationMode_ = -1;
#endif
	bool useNearest = outputFlags_ & OutputFlags::NEAREST;
	bool useStereo = gstate_c.Use(GPU_USE_SIMPLE_STEREO_PERSPECTIVE) && stereoPipeline_ != nullptr;  // TODO: Also check that the backend has support for it.
	const bool vrStereo = UseVRStereoSource();

	const bool usePostShader = usePostShader_ && !useStereo && !vrStereo && !(outputFlags_ & (OutputFlags::RB_SWIZZLE | OutputFlags::NO_POST_SHADER));
	const bool isFinalAtOutputResolution = usePostShader && postShaderFramebuffers_.size() < postShaderPipelines_.size();
	int lastWidth = srcWidth_;
	int lastHeight = srcHeight_;

	const OutputParams output = GetOutput();
	draw_->SetScissorRect(0, 0, output.pixelWidth, output.pixelHeight);

	OverlayLayout overlay;
	bool drawOverlay = false;
	if (!(outputFlags_ & OutputFlags::NATIVE_SIZE)) {
		const FRect frame = GetScreenFrame(config.bIgnoreScreenInsets, output);
		drawOverlay = GetOverlayLayout(config, frame.x, frame.y, frame.w, frame.h, &overlay) && PrepareOverlayTexture(overlay);
	}

	if (!srcFramebuffer_ && !srcTexture_) {
		// Bound blank. Keep the overlay up though, so it doesn't flicker during loading and such.
		if (drawOverlay) {
			DrawOverlay(overlay, output);
			draw_->Invalidate(InvalidationFlags::CACHED_RENDER_STATE);
		}
		presentedThisFrame_ = true;
		return;
	}

	if (drawOverlay && overlay.layer == OverlayLayer::Background) {
		DrawOverlay(overlay, output);
	}

	Draw::Pipeline *pipeline = (outputFlags_ & OutputFlags::RB_SWIZZLE) ? texColorRBSwizzle_ : texColor_;

	if (useStereo) {
		draw_->BindPipeline(stereoPipeline_);
		if (!BindSource(0, true)) {
			// Fall back
			draw_->BindPipeline(texColor_);
			useStereo = false;  // Otherwise we end up uploading the wrong uniforms
		}
	} else if (vrStereo) {
		draw_->BindPipeline(texColorStereo_);
		BindSource(0, true);
	} else {
		if (isFinalAtOutputResolution && previousFramebuffers_.empty()) {
			pipeline = postShaderPipelines_.back();
		}

		draw_->BindPipeline(pipeline);
		if (postShaderOutput_) {
			draw_->BindFramebufferAsTexture(postShaderOutput_, 0, Draw::Aspect::COLOR_BIT, 0);
		} else {
			BindSource(0, false);
		}
	}
	BindSource(1, false);

	PostShaderUniforms uniforms;
	if (isFinalAtOutputResolution && previousFramebuffers_.empty()) {
		CalculatePostShaderUniforms(lastWidth, lastHeight, (int)rc_.w, (int)rc_.h, &postShaderInfo_.back(), &uniforms);
		draw_->UpdateDynamicUniformBuffer(&uniforms, sizeof(uniforms));
		previousUniforms_ = uniforms;
	} else if (useStereo) {
		CalculatePostShaderUniforms(lastWidth, lastHeight, (int)rc_.w, (int)rc_.h, stereoShaderInfo_, &uniforms);
		draw_->UpdateDynamicUniformBuffer(&uniforms, sizeof(uniforms));
		previousUniforms_ = uniforms;
	} else {
		Draw::VsTexColUB ub{};
		memcpy(ub.WorldViewProj, output.rotMatrix.m, sizeof(float) * 16);
		draw_->UpdateDynamicUniformBuffer(&ub, sizeof(ub));
	}

	draw_->BindVertexBuffer(vdata_, 0);

	Draw::SamplerState *sampler = useNearest ? samplerNearest_ : samplerLinear_;
	draw_->BindSamplerStates(0, 1, &sampler);
	draw_->BindSamplerStates(1, 1, &sampler);
	if (isFinalAtOutputResolution && previousFramebuffers_.empty() && !postShaderInfo_.empty()) {
		BindAdvanceSamplers(&postShaderInfo_.back(), sampler);
	}

	auto setViewport = [&](float x, float y, float w, float h) {
		Draw::Viewport viewport{ x, y, w, h, 0.0f, 1.0f };
		draw_->SetViewport(viewport);
	};

	CardboardSettings cardboardSettings;
	GetCardboardSettings(config, output, &cardboardSettings);
	if (cardboardSettings.enabled) {
		// TODO: This could actually support stereo now, with an appropriate shader.

		// This is what the left eye sees.
		setViewport(cardboardSettings.leftEyeXPosition, cardboardSettings.screenYPosition, cardboardSettings.screenWidth, cardboardSettings.screenHeight);
		draw_->Draw(4, 0);

		// And this is the right eye, unless they're a pirate.
		setViewport(cardboardSettings.rightEyeXPosition, cardboardSettings.screenYPosition, cardboardSettings.screenWidth, cardboardSettings.screenHeight);
		draw_->Draw(4, 0);
	} else {
		setViewport(0.0f, 0.0f, (float)output.pixelWidth, (float)output.pixelHeight);
		draw_->Draw(4, 0);
	}

	if (drawOverlay && overlay.layer == OverlayLayer::Foreground) {
		DrawOverlay(overlay, output);
	}

	DoRelease(srcFramebuffer_);
	DoRelease(srcTexture_);

	// Unbinds all textures and samplers too, needed since sometimes a MakePixelTexture is deleted etc.
	draw_->Invalidate(InvalidationFlags::CACHED_RENDER_STATE);

	presentedThisFrame_ = true;
}

void PresentationCommon::CalculateRenderResolution(const DisplayLayoutConfig &config, int *width, int *height, int *scaleFactor, bool *upscaling, bool *ssaa) const {
	// Check if postprocessing shader is doing upscaling as it requires native resolution
	std::vector<const ShaderInfo *> shaderInfo;
	if (!g_Config.vPostShaderNames.empty()) {
		ReloadAllPostShaderInfo(draw_);
		RemoveUnknownPostShaders(&g_Config.vPostShaderNames);
		FixPostShaderOrder(&g_Config.vPostShaderNames);
		shaderInfo = GetFullPostShadersChain(g_Config.vPostShaderNames);
	}

	bool firstIsUpscalingFilter = shaderInfo.empty() ? false : shaderInfo.front()->isUpscalingFilter;
	int firstSSAAFilterLevel = shaderInfo.empty() ? 0 : shaderInfo.front()->SSAAFilterLevel;

	// In auto mode (zoom == 0), round up to an integer zoom factor for the render size.
	int zoom = g_Config.iInternalResolution;
	if (zoom == 0 || firstSSAAFilterLevel >= 2) {
		// auto mode, use the longest dimension
		if (!config.InternalRotationIsPortrait()) {
			zoom = (PSP_CoreParameter().pixelWidth + 479) / 480;
		} else {
			zoom = (PSP_CoreParameter().pixelHeight + 479) / 480;
		}
		if (firstSSAAFilterLevel >= 2)
			zoom *= firstSSAAFilterLevel;
	}
	if (zoom <= 1 || firstIsUpscalingFilter)
		zoom = 1;

	// Render targets have to fit in a texture. Framebuffers can be up to 1024 wide, but are usually 512 or less.
	// Elsewhere we only assume 512 for now, so old GPUs with a 2048 limit don't lose 3x and 4x.
#if PPSSPP_PLATFORM(IOS) || PPSSPP_PLATFORM(MAC)
	const int maxFramebufferWidth = 1024;
#else
	const int maxFramebufferWidth = 512;
#endif
	const int maxZoom = (int)draw_->GetDeviceCaps().maxTextureSize / maxFramebufferWidth;
	if (maxZoom >= 1 && zoom > maxZoom) {
		zoom = maxZoom;
	}

	if (upscaling) {
		*upscaling = firstIsUpscalingFilter;
		for (auto &info : shaderInfo) {
			*upscaling = *upscaling || info->isUpscalingFilter;
		}
	}
	if (ssaa) {
		*ssaa = firstSSAAFilterLevel >= 2;
		for (auto &info : shaderInfo) {
			*ssaa = *ssaa || info->SSAAFilterLevel >= 2;
		}
	}

	if (IsVREnabled()) {
		*width = 480 * zoom;
		*height = 480 * zoom;
	} else {
		// Note: We previously checked g_Config.IsPortrait (internal rotation) here but that was wrong -
		// we still render at 480x272 * zoom.
		*width = 480 * zoom;
		*height = 272 * zoom;
	}

	*scaleFactor = zoom;
}
