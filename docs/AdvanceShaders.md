# Advance shaders

Advance shaders are post-processing shaders with ReShade-style controls and
access to depth/normal buffers (phase 2a; material/light capture is a later
phase). They live in `PSP/SHADERS/ADVANCE/` on the memory stick and are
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
| `sampler3` | depth: linearized view depth in `.r` (0 near, 1 far), raw depth in `.g` |
| `sampler4` | normal: view-space, encoded rgb (`0.5,0.5,1.0` faces the camera) |
| `sampler5` | material (placeholder in phase 2a: original frame color) |
| `sampler6` | vertex color / light (placeholder in phase 2a: original frame color) |

Uniforms: `u_texelDelta`, `u_pixelDelta`, `u_time`, `u_timeDelta`,
`u_setting` (settings 1-4), `u_setting2` (settings 5-8), `u_depthParams`,
`u_video`, `u_vr`. Declare the ones you use, e.g. `uniform vec4 u_setting2;`.

`u_depthParams` is `(assumedNear, assumedFar, far/near, normalStrength)`,
currently `(1, 100, 100, 6)`.

## Phase 2a depth/normal: what the data really is

Before the post chain runs, two built-in passes generate sampler3/4 at
source resolution from the display framebuffer's depth attachment:

- **Depth** is the real GE depth buffer of the presented framebuffer,
  linearized with an assumed near/far ratio of 100 (the game's actual
  projection near/far aren't known at presentation time). `.r` is that
  approximation; `.g` is the untouched raw depth for shaders that want
  their own curve. HUD/2D drawn into the same framebuffer writes depth
  too, so menus and overlays show up in the depth map.
- **Normal** is derived from the linearized depth (screen-space gradient),
  not captured from GE vertex normals. Flat surfaces facing the camera
  read as `0.5,0.5,1.0`; silhouettes and depth discontinuities produce
  strong fringes. True GE normal/material capture (MRT during GE
  rendering) is phase 2b.
- If the source has no depth attachment (software rendering, video), or
  the buffers fail to allocate, sampler3/4 fall back to the original
  frame color so shaders still sample something defined.
- sampler5/6 are placeholders (original color) until phase 2b.

## Raw graphics extraction (planned)

Extracts land in `PSP/SHADERS/ADVANCE/RAW/<GAMEID>/<timestamp>/`:
`color.png`, `depth.png`, `normal.png`, `material.png`, `lights.json`,
`drawcalls.json`, and `textures/`.
