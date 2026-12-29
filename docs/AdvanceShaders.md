# Advance shaders

Advance shaders are post-processing shaders with ReShade-style controls and
access to depth/normal buffers derived from the rendered framebuffer's
depth attachment (default), or material/vertex-color buffers from
experimental GE capture. They live in `PSP/SHADERS/ADVANCE/` on the memory stick and are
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
| `sampler2` | previous frame (`UsePreviousFrame`) |
| `sampler3` | depth: log-encoded view depth in `.r` (`log(dist/near)/log(256)`, 0 near, 1 at near*256; recover distance as `near * pow(256, .r)`), raw depth in `.g`, display depth `pow(.r, 1.8)` in `.b`, sub-code fraction in `.a` (`.r + .a/255` is the precise value) |
| `sampler4` | normal: view-space, encoded rgb (`0.5,0.5,1.0` faces the camera) |
| `sampler5` | material: diffuse albedo rgb (no texture), specular mask a |
| `sampler6` | vertex color rgba |

Uniforms: `u_texelDelta`, `u_pixelDelta`, `u_time`, `u_timeDelta`,
`u_setting` (settings 1-4), `u_setting2` (settings 5-8), `u_depthParams`,
`u_video`, `u_vr`. Declare the ones you use, e.g. `uniform vec4 u_setting2;`.

`u_depthParams` is `(near, far, autoNear, autoFar)`. Near/far are the
game's actual projection near/far (tracked once per frame from the
first depth-writing 3D prim in presentation mode, from capture in
capture mode; assumed `(1, 100)` only before any 3D prim is seen).
AutoNear/autoFar are capture mode's scene depth range in `sampler3.r`
units; presentation mode reports `(0, 1)` and depth views use the
perceptual `.b` channel instead.

## Default mode: presentation depth

Depth comes directly from the source framebuffer's depth attachment —
the exact depth the color pass wrote — linearized with the tracked
projection near/far, at full source resolution. The normal is
reconstructed screen-space from that depth (edge-aware neighbor
selection, nominal 60° vertical FOV), so ground reads green, walls
vary with facing, and silhouettes don't halo. There is no geometry
capture or replay, so nothing can pop or flicker against the image,
and the cost is one or two fullscreen quad passes.

Tradeoffs: HUD/2D is included in the depth wherever it writes depth
(most HUD draws disable depth write, leaving scene depth underneath,
but through-mode draws that write depth will show). Normals are
screen-space approximations, not GE vertex normals. `sampler5`/`sampler6`
(material/vertex color) are bound to the original frame color in this
mode. The Advance buffer scale slider only applies to capture mode.

## Experimental capture mode: GE capture G-buffer

Enable with **Advance capture G-buffer (experimental)** in the Advance
shaders group (per game, default off).

While an advance shader is in the chain, eligible GE draws are recorded
as they are submitted (`GPU/Common/AdvanceCapture.cpp`): vertices are
decoded (skinning included), transformed through the game's actual
world/view/proj matrices and viewport on the CPU, and replayed into a
G-buffer at presentation time, before the post chain runs. The buffers
therefore follow the 3D world, not the display framebuffer.

- **Depth** (`sampler3`): `.r` is log-encoded view depth (see sampler table) normalized with the
  game's real projection near/far (derived from the proj matrix; sky and
  far geometry read 1), `.g` is raw NDC depth 0..1. Only opaque-ish 3D
  triangles are captured: through-mode (2D/HUD), clear mode, rectangles,
  draws with depth test and write both off, and alpha-blended draws whose
  alpha can be below 1 are excluded, so HUD/menus do not appear. Only
  draws targeting the dominant framebuffer of the frame are replayed, so
  render-to-texture passes don't pollute the buffer.
- **Normal** (`sampler4`): the GE vertex normal transformed by
  world then view (view-space, encoded rgb). Meshes without vertex
  normals (most world geometry in baked-lighting games) get the
  geometric face normal, oriented toward the camera.
- **Alpha test**: draws with a GE alpha test on texture alpha get a
  CPU-decoded pass/discard mask of the texture's level-0 alpha plane
  (all GE formats incl. CLUT via the loaded palette and DXT1/3/5,
  swizzle honored), packed into an atlas the replay shader discards
  on, so alpha-tested foliage no longer writes opaque rectangles.
  Limits: mip level is ignored, primary (vertex/material) alpha is
  assumed 1, DECAL texfunc is skipped (texture alpha doesn't reach
  the test there), repeat-wrapped triangles crossing a wrap boundary
  stay opaque, and at most 64 masks / 1M texels per frame are decoded.
- **Material** (`sampler5`): GE material diffuse (or vertex color when
  materialupdate selects it) in rgb, specular luminance in a. Texture
  albedo is not sampled yet.
- **Vertex color** (`sampler6`): interpolated vertex color.
- Capture is capped (320k expanded vertices per frame) and completely
  inert when no advance shader is in the chain. Performance: only the
  passes the chain actually samples are replayed (detected from
  `sampler3`..`sampler6` in the fragment source, unioned with
  `RequiresDepth`/`RequiresNormal`), depth/normal-only chains use a
  compact 40-byte replay vertex, alpha-test masks are cached across
  frames (keyed by texture + a content sample) with the mask atlas
  reused while the set is unchanged, and the G-buffer renders at
  `AdvanceBufferScale` (Display layout & effects > Advance shaders >
  Advance buffer scale, default 0.5x of the source framebuffer,
  0.25-1.0). Lower scale softens buffer edges; alignment is unchanged.
  The throttled `Advance buffers:` log line reports capture/replay ms,
  pass count, scale and alpha cache hits.
- Frame correspondence: recording accumulates until the actual
  display flip and is snapshotted there, so the G-buffer matches the
  displayed color frame even when a 30fps game renders across two
  vblanks. Duplicate presents between flips reuse the same buffers
  (no replay, no fallback alternation). Alpha masks are mipmapped
  coverage in the atlas, and sampler3 (depth) is bound nearest while
  sampler4 (normal) is linear, to keep silhouettes stable in motion.
- Splines/beziers and immediate-mode prims are not recorded yet.

If nothing was captured this frame (2D game, software rendering, capture
overflow before any draw), capture mode falls back to the presentation
depth passes above. If that also fails, sampler3-6 fall back to the
source color so shaders still sample something defined.

## Raw graphics extraction (planned)

Extracts land in `PSP/SHADERS/ADVANCE/RAW/<GAMEID>/<timestamp>/`:
`color.png`, `depth.png`, `normal.png`, `material.png`, `lights.json`,
`drawcalls.json`, and `textures/`.
