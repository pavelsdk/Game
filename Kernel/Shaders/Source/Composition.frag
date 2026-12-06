#version 450

// Tone mapping into the sRGB swapchain image (the sRGB format does the gamma
// encoding). The view transform is a push constant:
//   0 = AgX, the minimal Filament port of Blender's view transform (the
//       Blender 4.x default, so the engine matches the Blender preview), using
//       rec 2020 primaries,
//   1 = the ACES filmic approximation (Narkowicz),
//   2 = the Hable filmic curve (the Uncharted 2 operator), the Source 2
//       style look: punchy highlights, a filmic toe,
//   3 = the Khronos PBR Neutral operator (2023, Blender 4.2's "Khronos PBR
//       Neutral"): built for PBR content, the base colour and its saturation
//       survive the shoulder (no hue shift, no washed-out highlights),
//   4 = linear (a plain clamp, for LDR authored content).

layout(set = 0, binding = 0) uniform sampler2D ResolveSampler;

layout(push_constant) uniform PushData
{
        int ToneMap;
} Push;

layout(location = 0) in vec2 InUv;

layout(location = 0) out vec4 OutColor;

// https://iolite-engine.com/blog_posts/minimal_agx_implementation
// Mean error^2: 3.6705141e-06
vec3 AgXContrastApprox(vec3 x)
{
        vec3 x2 = x * x;
        vec3 x4 = x2 * x2;
        return + 15.5 * x4 * x2
                - 40.14 * x4 * x
                + 31.96 * x4
                - 6.868 * x2 * x
                + 0.4298 * x2
                + 0.1191 * x
                - 0.00232;
}

// AgX view transform based on Filament, which in turn is based on Blender's
// implementation using rec 2020 primaries
// (https://github.com/google/filament/pull/7236). Input: linear sRGB HDR,
// output: display linear sRGB (the swapchain format encodes).
// The matrices are written row-wise (the iolite / Filament sources list their
// ROWS): GLSL's mat3(vec3, vec3, vec3) takes COLUMNS, so each triple below is
// one column of the transposed matrix - the plain mat3(row, row, row) form
// fed the transform its transpose and shifted the whole image's hue (a
// visible blue cast).
vec3 AgXToneMapping(vec3 Color)
{
        const mat3 AgXInsetMatrix = transpose(mat3(
                vec3(0.856627153315983, 0.137318972929847, 0.11189821299995),
                vec3(0.0951212405381588, 0.761241990602591, 0.0767994186031903),
                vec3(0.0482516061458583, 0.101439036467562, 0.811302368396859)));
        const mat3 AgXOutsetMatrix = transpose(mat3(
                vec3(1.1271005818144368, -0.1413297634984383, -0.14132976349843826),
                vec3(-0.11060664309660323, 1.157823702216272, -0.11060664309660294),
                vec3(-0.016493938717834573, -0.016493938717834257, 1.2519364065950405)));
        // LOG2_MIN = -10.0, LOG2_MAX = 6.5, MIDDLE_GRAY = 0.18
        const float AgXMinEv = -12.47393;
        const float AgXMaxEv = 4.026069;
        const mat3 LinearSrgbToLinearRec2020 = transpose(mat3(
                vec3(0.6274, 0.0691, 0.0164),
                vec3(0.3293, 0.9195, 0.0880),
                vec3(0.0433, 0.0113, 0.8956)));
        const mat3 LinearRec2020ToLinearSrgb = transpose(mat3(
                vec3(1.6605, -0.1246, -0.0182),
                vec3(-0.5876, 1.1329, -0.1006),
                vec3(-0.0728, -0.0083, 1.1187)));

        Color = LinearSrgbToLinearRec2020 * Color;
        Color = AgXInsetMatrix * Color;
        Color = max(Color, vec3(1e-10)); // log2 encoding: no zeros or negatives
        Color = log2(Color);
        Color = (Color - AgXMinEv) / (AgXMaxEv - AgXMinEv);
        Color = clamp(Color, 0.0, 1.0);
        Color = AgXContrastApprox(Color); // the sigmoid (base contrast look)
        Color = AgXOutsetMatrix * Color;
        Color = pow(max(Color, vec3(0.0)), vec3(2.2)); // linearize
        Color = LinearRec2020ToLinearSrgb * Color;
        return clamp(Color, 0.0, 1.0);
}

// ACES filmic approximation (Narkowicz).
vec3 AcesToneMapping(vec3 Color)
{
        return clamp((Color * (2.51 * Color + 0.03)) / (Color * (2.43 * Color + 0.59) + 0.14), 0.0, 1.0);
}

/* The Hable filmic curve ("Filmic Tonemapping Operators", Hable 2010 - the
 * Uncharted 2 operator): a rational toe-shoulder per channel, normalized
 * so the white point W maps to 1.0. The look Source 2 popularized: the
 * crushed toe keeps dark interiors readable, the shoulder rolls the
 * highlights off without AgX's desaturation. */
vec3 HableCurve(vec3 Color)
{
        const float A = 0.15;
        const float B = 0.50;
        const float C = 0.10;
        const float D = 0.20;
        const float E = 0.02;
        const float F = 0.30;

        return ((Color * (A * Color + C * B) + D * E)
                / (Color * (A * Color + B) + D * F)) - E / F;
}

vec3 HableToneMapping(vec3 Color)
{
        const vec3 WhitePoint = vec3(11.2);

        Color = max(Color, vec3(0.0)); // the rational curve reads only non-negative input
        return clamp(HableCurve(Color) / HableCurve(WhitePoint), 0.0, 1.0);
}

/* The Khronos PBR Neutral tone mapper (KhronosGroup/ToneMapping, 2023 -
 * Blender 4.2 ships it as the "Khronos PBR Neutral" view transform):
 * made for PBR content, so the base colour and its saturation survive the
 * shoulder - no hue shift, the colour is exact in [0.08, 0.8] and the
 * highlights desaturate only partially as they roll off. Input: linear sRGB
 * (rec 709 primaries) HDR, output: linear sRGB. */
vec3 PbrNeutralToneMapping(vec3 Color)
{
        const float StartCompression = 0.8 - 0.04;
        const float Desaturation = 0.15;

        float Low = min(Color.r, min(Color.g, Color.b));
        float Offset = Low < 0.08 ? Low - 6.25 * Low * Low : 0.04;
        Color -= Offset;
        float Peak = max(Color.r, max(Color.g, Color.b));
        if (Peak < StartCompression)
        {
                return Color;
        }
        const float D = 1.0 - StartCompression;
        float NewPeak = 1.0 - D * D / (Peak + D - StartCompression);
        Color *= NewPeak / Peak;
        float G = 1.0 - 1.0 / (Desaturation * (Peak - NewPeak) + 1.0);
        return mix(Color, vec3(NewPeak), G);
}

void main()
{
        vec3 Color = texture(ResolveSampler, InUv).rgb;
        if (Push.ToneMap == 0)
        {
                Color = AgXToneMapping(Color);
        }
        else if (Push.ToneMap == 1)
        {
                Color = AcesToneMapping(Color);
        }
        else if (Push.ToneMap == 2)
        {
                Color = HableToneMapping(Color);
        }
        else if (Push.ToneMap == 3)
        {
                Color = PbrNeutralToneMapping(Color);
        }
        else
        {
                Color = clamp(Color, 0.0, 1.0);
        }
        OutColor = vec4(Color, 1.0);
}
