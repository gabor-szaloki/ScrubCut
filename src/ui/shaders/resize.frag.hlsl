// Lanczos-3 resize along one axis; run once per axis. Used to shrink exported
// frames on the GPU, so only the small result is read back. Matches swscale's
// "lanczos": the kernel widens with the shrink factor, so every source pixel
// counts and fine detail doesn't alias.
// Resource bindings follow the SDL_GPU HLSL convention for fragment shaders.

Texture2D uTex : register(t0, space2);
SamplerState uSmp : register(s0, space2);

cbuffer ResizeParams : register(b0, space3) {
    int uAxis;       // 0 = horizontal, 1 = vertical
    float uSrcSize;  // source size along the axis, in pixels
    float uDstSize;
    float _pad;
};

static const float PI = 3.14159265;

float lanczos3(float x) {
    x = abs(x);
    if (x < 1e-4) return 1.0;
    if (x >= 3.0) return 0.0;
    float px = PI * x;
    return 3.0 * sin(px) * sin(px / 3.0) / (px * px);
}

float4 main(float2 uv : TEXCOORD0) : SV_Target0 {
    float scale = max(uSrcSize / uDstSize, 1.0);
    float center = (uAxis == 0 ? uv.x : uv.y) * uSrcSize;
    int first = (int)ceil(center - 3.0 * scale - 0.5);
    int last = (int)floor(center + 3.0 * scale - 0.5);

    float3 sum = 0.0;
    float total = 0.0;
    for (int i = first; i <= last; i++) {
        float pos = (float)i + 0.5;  // texel center, so no bilinear blending
        float w = lanczos3((pos - center) / scale);
        float2 at = (uAxis == 0) ? float2(pos / uSrcSize, uv.y) : float2(uv.x, pos / uSrcSize);
        sum += w * uTex.SampleLevel(uSmp, at, 0).rgb;
        total += w;
    }
    return float4(sum / total, 1.0);
}
