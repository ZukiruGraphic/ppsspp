# Advance shaders

Advance shaders are post-processing shaders with ReShade-style controls and
(in later phases) access to depth/normal/material buffers from the GE
pipeline. They live in `PSP/SHADERS/ADVANCE/` on the memory stick and are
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
- `RequiresDepth` / `RequiresNormal` — the shader needs sampler3/sampler4
  (shown as a hint in the UI; buffers arrive in a later phase).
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
| `sampler3` | depth (planned: linear view depth in `.r`, raw in `.g`) |
| `sampler4` | normal (planned: view-space, encoded rgb) |
| `sampler5` | material (planned: albedo rgb + specular mask a) |
| `sampler6` | vertex color / light accumulation (planned) |

Uniforms: `u_texelDelta`, `u_pixelDelta`, `u_time`, `u_timeDelta`,
`u_setting` (settings 1-4), `u_setting2` (settings 5-8), `u_video`,
`u_vr`. Declare the ones you use, e.g. `uniform vec4 u_setting2;`.

## Raw graphics extraction (planned)

Extracts land in `PSP/SHADERS/ADVANCE/RAW/<GAMEID>/<timestamp>/`:
`color.png`, `depth.png`, `normal.png`, `material.png`, `lights.json`,
`drawcalls.json`, and `textures/`.
