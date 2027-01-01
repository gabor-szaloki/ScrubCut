// Video pass: convert YUV planes to R'G'B' and, for HDR, decode the transfer
// (PQ or HLG), gamut-map BT.2020 -> BT.709 in linear light, apply the selected
// operator, sRGB-encode. SDR video is display-ready after the YUV step.
// Resource bindings follow the SDL_GPU HLSL convention for fragment shaders:
// texture/sampler pairs in space2, uniform buffers in space3.

// uTex0: RGB, Y, or packed YUYV. uTex1: U, or interleaved UV. uTex2: V.
Texture2D uTex0 : register(t0, space2);
Texture2D uTex1 : register(t1, space2);
Texture2D uTex2 : register(t2, space2);
SamplerState uSmp0 : register(s0, space2);
SamplerState uSmp1 : register(s1, space2);
SamplerState uSmp2 : register(s2, space2);

cbuffer TonemapParams : register(b0, space3) {
    int uTransfer;    // 0 = PQ, 1 = HLG, 2 = SDR (output as is)
    int uPrimaries;   // matches the VideoColorPrimaries enum: 0=709, 1=2020, 2=P3
    int uTonemapper;  // matches the Tonemapper enum
    float uPeakNits;  // brightest content level, passthrough only
    int uOutputMode;  // 0 = SDR (tone-map to [0,1]), 1 = HDR passthrough
    float uHeadroom;  // display headroom in SDR-white units (>= 1), passthrough only
    float uWhiteNits; // content nits shown at SDR white, passthrough only
    int uInput;       // 0 = RGB, 1 = planar Y/U/V, 2 = Y + interleaved UV, 3 = packed YUYV
    float4 uCrop;     // texture uv = picture uv * xy + zw (decoder textures can be larger)
    float4 uChroma;   // chroma uv = luma uv * xy + zw (subsampling and siting)
    float4 uChromaRange; // chroma uv inside the picture: min xy, max zw
    float4 uToRGB[3]; // R'G'B' = dot(row, (Y, U, V, 1))
};

// SMPTE ST 2084 (PQ) EOTF: encoded [0,1] -> linear, 1.0 == 10000 nits.
float3 pqEotf(float3 e) {
    const float m1 = 0.1593017578125;
    const float m2 = 78.84375;
    const float c1 = 0.8359375;
    const float c2 = 18.8515625;
    const float c3 = 18.6875;
    float3 ep = pow(max(e, 0.0), 1.0 / m2);
    float3 num = max(ep - c1, 0.0);
    float3 den = c2 - c3 * ep;
    return pow(num / den, 1.0 / m1);
}

// Inverse of pqEotf.
float pqInvEotf(float y) {
    const float m1 = 0.1593017578125;
    const float m2 = 78.84375;
    const float c1 = 0.8359375;
    const float c2 = 18.8515625;
    const float c3 = 18.6875;
    float p = pow(max(y, 0.0), m1);
    return pow((c1 + c2 * p) / (1.0 + c3 * p), m2);
}

// ITU-R BT.2390 EETF: fit content graded for `src` nits onto a display that
// reaches `dst`, by rolling off highlights in PQ space. Identity up to a knee,
// and everywhere if the display is bright enough. The knee starts earlier than
// in the report (offset 1.0, not 0.5), like mpv/libplacebo by default: it leaves
// highlights more contrast.
float bt2390(float nits, float src, float dst) {
    const float kKneeOffset = 1.0;
    float srcPq = pqInvEotf(src / 10000.0);
    float peak = pqInvEotf(dst / 10000.0) / srcPq;
    float knee = max((1.0 + kKneeOffset) * peak - kKneeOffset, 0.0);
    float x = min(pqInvEotf(nits / 10000.0) / srcPq, 1.0);
    if (peak >= 1.0 || x <= knee)
        return nits;
    float t = (x - knee) / (1.0 - knee);
    float t2 = t * t;
    float t3 = t2 * t;
    x = (2.0 * t3 - 3.0 * t2 + 1.0) * knee + (t3 - 2.0 * t2 + t) * (1.0 - knee)
        + (-2.0 * t3 + 3.0 * t2) * peak;
    return pqEotf((x * srcPq).xxx).x * 10000.0;
}

// HLG inverse-OETF (encoded [0,1] -> scene linear [0,1]).
float3 hlgInvOetf(float3 e) {
    const float a = 0.17883277;
    const float b = 0.28466892; // 1 - 4a
    const float c = 0.55991073; // 0.5 - a*ln(4a)
    float3 lo = (e * e) / 3.0;
    float3 hi = (exp((e - c) / a) + b) / 12.0;
    return lerp(lo, hi, step(0.5, e));
}

// Gamut -> BT.709 in linear light (row-major, applied as mul(M, v)).
static const float3x3 bt2020_to_709 = float3x3(
     1.660491, -0.587641, -0.072850,
    -0.124550,  1.132900, -0.008349,
    -0.018151, -0.100579,  1.118730
);
// Display P3 (D65 white, shared with BT.709, so no chromatic adaptation). Also
// used for DCI-P3, whose different white point is a minor approximation here.
static const float3x3 p3_to_709 = float3x3(
     1.224940, -0.224940,  0.000000,
    -0.042057,  1.042057,  0.000000,
    -0.019638, -0.078636,  1.098274
);

// --- Tone-mapping operators. Each maps linear (1.0 == SDR diffuse white) to
// display-linear [0,1]; the sRGB OETF is applied afterwards. ---

// Reinhard tone curve: x / (1 + x). Maps 1.0 to 0.5.
float3 reinhard(float3 x) {
    return x / (1.0 + x);
}

// Hable / "Uncharted 2" filmic, matching VLC 3 HDR->SDR shader
// http://filmicworlds.com/blog/filmic-tonemapping-operators/
float3 hableCurve(float3 x) {
    const float A = 0.15, B = 0.50, C = 0.10, D = 0.20, E = 0.02, F = 0.30;
    return ((x * (A * x + C * B) + D * E) / (x * (A * x + B) + D * F)) - E / F;
}
float3 uncharted2(float3 x) {
    const float W = 11.2;
    const float exposureBias = 2.0;
    return hableCurve(exposureBias * x) / hableCurve(float3(W, W, W));
}

// Narkowicz ACES filmic approximation.
// https://knarkowicz.wordpress.com/2016/01/06/aces-filmic-tone-mapping-curve/
float3 aces(float3 x) {
    const float a = 2.51, b = 0.03, c = 2.43, d = 0.59, e = 0.14;
    return (x * (a * x + b)) / (x * (c * x + d) + e);
}

// AgX (Troy Sobotka), minimal approximation by Benjamin Wrensch, using the
// neutral "default" look (no contrast/saturation adjustment). Operates through
// its own input/output matrices and outputs display-encoded values.
// https://iolite-engine.com/blog_posts/minimal_agx_implementation
float3 agxContrast(float3 x) {
    float3 x2 = x * x;
    float3 x4 = x2 * x2;
    return + 15.5     * x4 * x2
           - 40.14    * x4 * x
           + 31.96    * x4
           - 6.868    * x2 * x
           + 0.4298   * x2
           + 0.1191   * x
           - 0.00232;
}
float3 agxInner(float3 val) {
    const float3x3 agx_in = float3x3(
        0.842479062253094,  0.0784335999999992, 0.0792237451477643,
        0.0423282422610123, 0.878468636469772,  0.0791661274605434,
        0.0423756549057051, 0.0784336,          0.879142973793104);
    const float min_ev = -12.47393;
    const float max_ev = 4.026069;
    val = mul(agx_in, val);
    val = clamp(log2(max(val, 1e-10)), min_ev, max_ev);
    val = (val - min_ev) / (max_ev - min_ev);
    return agxContrast(val);
}
// AgX output transform. The result is display-encoded (no further OETF needed).
float3 agx(float3 val) {
    const float3x3 agx_out = float3x3(
         1.19687900512017,   -0.0980208811401368, -0.0990297440797205,
        -0.0528968517574562,  1.15190312990417,   -0.0989611768448433,
        -0.0529716355144438, -0.0980434501171241,  1.15107367264116);
    return mul(agx_out, agxInner(val));
}

// Extended sRGB OETF: the standard piecewise curve, continued monotonically
// past 1.0. Used unclamped by the HDR passthrough path; the SDR path clamps
// its input first.
float3 srgbExt(float3 c) {
    c = max(c, 0.0);
    float3 lo = 12.92 * c;
    float3 hi = 1.055 * pow(c, 1.0 / 2.4) - 0.055;
    return lerp(hi, lo, step(c, 0.0031308));
}

float3 srgb(float3 c) {
    return srgbExt(clamp(c, 0.0, 1.0));
}

// Encoded R'G'B' of the source pixel. Drawn 1:1, so luma hits texel centers;
// chroma is interpolated up to full resolution.
float3 sampleSource(float2 uv) {
    uv = uv * uCrop.xy + uCrop.zw;
    float4 t0 = uTex0.Sample(uSmp0, uv);
    float2 cuv = clamp(uv * uChroma.xy + uChroma.zw, uChromaRange.xy, uChromaRange.zw);
    float2 t1 = uTex1.Sample(uSmp1, cuv).rg;
    float t2 = uTex2.Sample(uSmp2, cuv).r;
    if (uInput == 0)
        return t0.rgb;
    float4 yuv = float4(t0.r, t1.r, (uInput == 2) ? t1.g : t2, 1.0);
    if (uInput == 3) {
        // Each texel holds two pixels: Y0 U Y1 V.
        float2 size;
        uTex0.GetDimensions(size.x, size.y);
        int2 pos = int2(uv * uChroma.xy * float2(size.x * 2.0, size.y));
        float4 pair = uTex0.Load(int3(pos.x >> 1, pos.y, 0));
        yuv.x = (pos.x & 1) ? pair.b : pair.r;
        yuv.yz = uTex0.Sample(uSmp0, cuv).ga;
    }
    return saturate(float3(dot(uToRGB[0], yuv), dot(uToRGB[1], yuv), dot(uToRGB[2], yuv)));
}

float4 main(float2 vUV : TEXCOORD0) : SV_Target {
    float3 e = sampleSource(vUV);
    if (uTransfer == 2)
        return float4(e, 1.0);

    float3 lin; // linear BT.2020, in nits
    if (uTransfer == 1) {
        // HLG: apply the reference OOTF to ~1000-nit display light.
        float3 s = hlgInvOetf(e);
        float Ys = max(dot(s, float3(0.2627, 0.6780, 0.0593)), 1e-6);
        lin = s * pow(Ys, 0.2) * 1000.0; // system gamma 1.2
    } else {
        lin = pqEotf(e) * 10000.0;
    }

    // Convert the source gamut to BT.709 in linear light.
    float3 rgb;
    if (uPrimaries == 0)      rgb = lin;                      // already BT.709
    else if (uPrimaries == 2) rgb = mul(p3_to_709, lin);      // Display P3 (D65)
    else                      rgb = mul(bt2020_to_709, lin);  // BT.2020 (and default)

    rgb = max(rgb, 0.0);

    // HDR passthrough (HDR display): the scene's unit is "SDR white", so scale
    // by the content level that belongs there (see App::ProcessVideoFrame).
    // Windows: the actual SDR white, which keeps content nits absolute. macOS:
    // the 203-nit HDR reference white. Highlights beyond the display's headroom
    // are compressed by the brightest channel, all three by the same factor, so
    // they keep their hue. Extended-sRGB encoded unclamped for the FP16 scene
    // target. No tone-mapping operator applies.
    if (uOutputMode == 1) {
        float m = max(rgb.r, max(rgb.g, rgb.b));
        float limit = uHeadroom * uWhiteNits;
        rgb *= min(bt2390(m, uPeakNits, limit), limit) / max(m, 1e-6);
        rgb /= uWhiteNits;
        return float4(srgbExt(rgb), 1.0);
    }

    // Scale nits into the operators' working range (1.0 ~= SDR diffuse white).
    rgb = rgb / 200.0;

    // AgX outputs display-encoded values; the others output linear and take the
    // sRGB OETF below.
    float3 mapped;
    bool encoded = false;
    if (uTonemapper == 1)      mapped = reinhard(rgb);
    else if (uTonemapper == 2) mapped = uncharted2(rgb);
    else if (uTonemapper == 3) mapped = aces(rgb);
    else if (uTonemapper == 4) { mapped = agx(rgb); encoded = true; }
    else                       mapped = rgb;  // None (0): linearize + gamut only, hard clip

    if (!encoded)
        mapped = srgb(mapped);
    return float4(clamp(mapped, 0.0, 1.0), 1.0);
}
