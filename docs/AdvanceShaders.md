# Advance shaders

Advance shaders are post-processing shaders with ReShade-style controls and
access to a depth buffer derived from the rendered framebuffer's depth
attachment, plus normal/material/vertex-color buffers replayed from the
physical GE vertex geometry (GE capture). They live in `PSP/SHADERS/ADVANCE/` on the memory stick and are
managed from Settings > Graphics > Display layout & effects > Advance
shaders. They run in the same chain as regular postprocessing shaders.

## Ini format

Same identity format as regular post-processing shaders, extended:

```ini
[AdvanceSSAO]
Name = - Z Advance SSAO
Author = Zukiru Graphic
Vertex = vertex.vsh
Fragment = AdvanceSSAO.fsh
Advance = True
RequiresDepth = True
RequiresNormal = True
SettingName1 = Radius
SettingType1 = slider
SettingDefaultValue1 = 0.5
SettingMinValue1 = 0.0
SettingMaxValue1 = 2.0
SettingStep1 = 0.01
SettingName2 = Quality
SettingType2 = cycle
SettingOptions2 = Low|Medium|High
SettingDefaultValue2 = 1
SettingDefine2 = SSAO_QUALITY
SettingName3 = Blur
SettingType3 = toggle
SettingDefaultValue3 = 1
```

New keys (stock PPSSPP ignores them):

- `Advance` — list in the Advance shaders group. Shaders in the `ADVANCE`
  subfolder are scanned too; set this so they are grouped correctly.
- `RequiresDepth` / `RequiresNormal` — the shader needs sampler3/sampler4.
  Any `Advance = True` shader also gets them bound.
- `SettingTypeN` — `slider` (default), `toggle`, `value`, or `cycle`.
- `SettingOptionsN` — pipe-separated labels for `cycle`; the stored value
  is the selected index.
- `SettingDefineN` — injects `#define NAME <int value>` into both shader
  stages before compiling. Changing the setting recompiles the shader.

Up to 8 settings per shader. Values are stored per game in
`mPostShaderSetting` under `<Section>SettingCurrentValueN`, like regular
post shader settings.

## Sampler / uniform contract

| Binding | Content |
|---|---|
| `sampler0` | chain input (previous pass output) |
| `sampler1` | original frame color |

Sample effect shaders composite onto `sampler0` (chain input), never
`sampler1`, so enabling several advance shaders stacks their effects
in chain order; the ui_mask restore also returns the chain input.
SSR reflects the chain input too, fades reflection on curved entity
normals, and rejects self-hits / discontinuous thin-geometry hits so
characters do not look stretched. Thin cutout cards (grass/flower
billboards) keep their alpha-test cutout shape in the G-buffer: the
replay UV remap accepts a full-width card (uv 0.004..0.996) and only
falls back to opaque when the raw uv range crosses an integer
repeat boundary inside the triangle, which per-vertex remapping
cannot represent. A wide same-surface ring check in both SSR and
SSAO additionally fades thin cards, so they do not paint ghost
rectangles; blended textured draws without an alpha test also get
an alpha mask in capture. SSAO weights both receiver and
occluder by alpha-cutout coverage (normal-alpha fraction nearby), so
transparent foliage/fence texels neither receive nor cast full AO.
| `sampler2` | previous frame (`UsePreviousFrame`) |
| `sampler3` | depth: log-encoded view depth in `.r` (`log(dist/near)/log(256)`, 0 near, 1 at near*256; recover distance as `near * pow(256, .r)`), raw depth in `.g`, display depth `pow(.r, 1.8)` in `.b`, sub-code fraction in `.a` (`.r + .a/255` is the precise value) |
| `sampler4` | normal: view-space, encoded rgb (`0.5,0.5,1.0` faces the camera), alpha 1 on physical geometry. Sky/cubemap/background and clear areas have no normal: `vec4(0,0,0,0)` — test `texture2D(sampler4, uv).a < 0.5` and skip lighting/reflection there |
| `sampler5` | material: diffuse albedo rgb (no texture), specular mask a |
| `sampler6` | vertex color rgba; alpha 0 (vec4(0)) on sky/background, values on real geometry unchanged |
| `sampler7` | ui_mask: alpha-weighted 1 where UI/HUD/text/icons (through-mode draws) cover the pixel, 0 for 3D world and sky/cubemap/background. Transparent UI texels are cut by the alpha mask; fullscreen overlays below 0.1 alpha are ignored |

Uniforms: `u_texelDelta`, `u_pixelDelta`, `u_time`, `u_timeDelta`,
`u_setting` (settings 1-4), `u_setting2` (settings 5-8), `u_depthParams`,
`u_video`, `u_vr`, plus the GE light/material set below. Declare the
ones you use, e.g. `uniform vec4 u_setting2;`.

GE lights/material (snapshotted per frame from the first eligible 3D
prim, preferring a lighting-enabled one; all view space, matching
sampler4 normals — the GE lights in view space, so no view matrix is
needed and the camera is the origin):

- `u_lightPos[4]` — xyz view-space position (point/spot) or normalized
  to-light direction (directional, the usual sun), w = GE light type
  (0 directional, 1 point, 2 spot, 3 unknown).
- `u_lightDir[4]` — xyz normalized to-light direction (spot: GE spot
  direction), w = computation (0 diffuse, 1 diffuse+specular,
  2 powered diffuse).
- `u_lightColor[4]` / `u_lightAmbient[4]` / `u_lightSpecular[4]` —
  rgb color, a = enabled (lighting on and channel on). Registers keep
  their values while lighting is off for baked draws, so a shader may
  deliberately use a disabled light's direction/color as the sun.
- `u_ambientColor`, `u_materialAmbient` (a = material alpha),
  `u_materialDiffuse`, `u_materialSpecular` (a = specular coefficient),
  `u_materialEmissive` — of the snapshotted prim; per-pixel material
  is sampler5.
- `u_cameraPos` — xyz camera world position, w = lighting enabled.
- `u_lightState` — x materialupdate bits (1/2/4 = ambient/diffuse/
  specular taken from vertex color), y secondary color, z snapshot
  prim had vertex color, w valid.
- `u_projParams` — exact projection coefficients
  `(proj[0], proj[5], proj[8], proj[9])`. View position from depth:
  `dist = u_depthParams.x * pow(256, d.r + d.a/255)`,
  `ndc = uv*2-1`,
  `viewPos = vec3(dist*(ndc.x+u_projParams.z)/u_projParams.x,
  dist*(ndc.y+u_projParams.w)/u_projParams.y, -dist)`.
  This is exact, not a nominal-FOV reconstruction, and is what
  AdvanceSSR raymarches with.

Vertex color from the vertex shader file: the pack `vertex.vsh`
declares `varying vec4 v_vcolor;`, initialized white. Edit it (or
ship your own vertex file, see AdvanceVColorTint.vsh) to tint the
vertex color per screen vertex; fragment shaders multiply sampler6
by `v_vcolor`. This is the post vertex stage — it does not rewrite
the GE's own vertex colors in the color pass.

Keeping effects off the UI: sample sampler7 and mix back to the
original color, `mix(effect, original, ui)`. AdvanceSSR and
AdvanceSunRelight do this by default; AdvanceUIMaskView shows the
mask (white/magenta = UI, black/dim = 3D + sky).

Keeping effects off the sky: sampler4 is `vec4(0)` wherever no
physical geometry was captured (sky/cubemap/background draws write
no depth and are excluded from capture; the replay clears to 0 and
the reconstruction fallback writes 0 at cleared depth). Gate
lighting/reflection on the alpha, e.g.
`float hasNormal = step(0.5, texture2D(sampler4, uv).a);` and mix
back to the original color where it is 0, as AdvanceSunRelight and
AdvanceSSR do. Distant geometry that does write depth (the mountain
ring around a village) is a physical object, not sky: it keeps its
normal/material/vcolor however far it is, and dirlight may light it.
Only true sky/cubemap reads 0: no depth write, through/clear mode,
or a translucent textured layer (alpha blending with an alpha test
that passes every texel, e.g. GEQUAL ref 0 — the MHP2G village sky
dome is textured, depth-writing geometry of exactly that kind, and
its texture alpha is the coverage the color pass blends with).
Presentation depth (sampler3) is not reclassified.
Normal debug views display sky as black.

`u_depthParams` is `(near, far, autoNear, autoFar)`. Near/far are the
game's actual projection near/far (tracked once per frame from the
first depth-writing 3D prim in presentation mode, from capture in
capture mode; assumed `(1, 100)` only before any 3D prim is seen).
AutoNear/autoFar are capture mode's scene depth range in `sampler3.r`
units; presentation mode reports `(0, 1)` and depth views use the
perceptual `.b` channel instead.

## Default mode: presentation depth + vertex normal (hybrid)

Depth (`sampler3`) comes directly from the source framebuffer's depth
attachment — the exact depth the color pass wrote — linearized with the
tracked projection near/far, at full source resolution. Nothing about
this path changes when a normal/material shader is added.

Normal (`sampler4`), material (`sampler5`) and vertex color
(`sampler6`) come from GE capture replay: eligible GE draws are recorded
as they are submitted (`GPU/Common/AdvanceCapture.cpp`), vertices are
decoded (skinning included), transformed through the game's actual
world/view/proj matrices and viewport on the CPU, and replayed into
full-source-resolution buffers at presentation time. The normal is the
GE vertex normal transformed by world then view (view-space, encoded
rgb); meshes without vertex normals (most world geometry in
baked-lighting games) get the geometric face normal, smoothed over
shared vertices within a prim and oriented toward the camera. Flat
surfaces therefore read as one clean normal color with sharp,
texel-aligned edges, usable for per-pixel lighting/detail shaders.

Screen-space normal reconstruction from depth is **not** used: it reads
as an emboss effect whose chromatic edges are shifted off the geometry
(the gradient footprint displaces the normal change from the silhouette),
which ruins detail accuracy. Reconstruction remains only as a fallback
when capture produced nothing (2D game, painter-sorted world with no
depth writes, capture failure).

Capture rules and performance:

- Only depth-writing, depth-tested opaque-ish 3D triangles are recorded:
  through-mode (2D/HUD), clear mode, rectangles, color-masked prepass
  draws, draws without depth write or depth test (skybox/background
  fill, glow, painter layers — replaying those parked at far covered
  the sky with huge flat polygons), and alpha-blended draws whose alpha
  can be below 1 are excluded. Only draws targeting the dominant
  framebuffer of the frame are replayed.
- Capture runs only while the chain samples sampler4/5/6. A depth-only
  chain captures nothing and pays only the presentation depth quad.
  Only the sampled passes are replayed, depth/normal-only chains use a
  compact 40-byte replay vertex, alpha-test masks are cached across
  frames with the atlas reused while the set is unchanged, and the
  per-vertex log-depth computation is skipped when depth is not
  captured. Buffers are full source resolution and sampled nearest:
  half-res linear upscale shifted/fringed normal edges.
- Alpha test: draws with a GE alpha test on texture alpha get a
  CPU-decoded pass/discard mask of the texture's level-0 alpha plane
  (all GE formats incl. CLUT via the loaded palette and DXT1/3/5,
  swizzle honored), packed into an atlas the replay shader discards
  on per texel (nearest, no mips), so alpha-tested foliage does not
  write opaque rectangles. Limits: mip level is ignored, primary
  (vertex/material) alpha is assumed 1, DECAL texfunc is skipped, and
  repeat-wrapped triangles crossing a wrap boundary stay opaque.
- Material (`sampler5`): GE material diffuse (or vertex color when
  materialupdate selects it) in rgb, specular luminance in a. Texture
  albedo is not sampled yet. Vertex color (`sampler6`): interpolated
  vertex color.
- Frame correspondence: recording accumulates until the actual display
  flip and is snapshotted there, so the buffers match the displayed
  color frame even when a 30fps game renders across two vblanks.
  Duplicate presents between flips reuse the same buffers.
- Capture is capped (320k expanded vertices per frame) and completely
  inert when no advance shader is in the chain. The throttled
  `Advance buffers:` log line reports capture/replay ms and pass count.
- Splines/beziers and immediate-mode prims are not recorded yet.
- Tradeoff: HUD/2D is included in the depth wherever it writes depth
  (most HUD draws disable depth write, leaving scene depth underneath),
  but never in the normal/material buffers.

## Experimental: capture depth too

**Advance capture depth too (experimental)** in the Advance shaders
group (per game, default off) additionally forces `sampler3` through
capture replay instead of the presentation depth attachment (HUD-free
depth, with the capture auto range in `u_depthParams.zw`). Heavier and
not needed for the normal buffer, which is always vertex geometry.

## Raw graphics extraction (planned)

Extracts land in `PSP/SHADERS/ADVANCE/RAW/<GAMEID>/<timestamp>/`:
`color.png`, `depth.png`, `normal.png`, `material.png`, `lights.json`,
`drawcalls.json`, and `textures/`.

Sample pack debug/effect shaders: AdvanceVColorView shows the raw
base vertex color (sampler6) before texture blending;
AdvanceRemoveAO estimates baked AO/shading from vertex-color
luminance and divides it out of the frame (hue preserved, gain
clamped, strength/mode controls; baked directional shading and AO
are the same signal and cannot be separated, texture-baked AO
stays). Gain fades back to 1 near white and a soft-knee rolloff
compresses highlights instead of hard clipping, so bright textures
(snow roofs, pale walls) are not burned while shadows/midtones keep
the full lift; defaults Strength 0.85, Max Gain 1.8. Both exclude
UI via sampler7 and leave sky untouched.

SSR accuracy: AdvanceSSR marches in screen space (projected uv,
perspective-correct 1/dist, fine steps near the surface, binary
refine) and accepts only on-screen hits — edge fade on both axes,
front-facing hit normal with alpha 1 (sky never hits), adaptive
thickness, stretch rejection. Off-screen geometry cannot reflect
in SSR; those rays fade to no reflection instead of sampling
clamped edge color (the stretched/pulled look). Defaults:
Strength 0.9, Max Distance 6000, Thickness 80, Fresnel 1.0,
Steps 48, Edge Fade 0.12. Saved slider values override defaults.

SSAO: AdvanceSSAO is a view-space hemisphere kernel oriented by
sampler4 normal, noise-rotated per pixel, with range check;
sky and UI are excluded. Radius slider maps to view units.
