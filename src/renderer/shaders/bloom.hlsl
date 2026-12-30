// NOTICE: parts of this file are adapted from, or describe, Echo VR's shaders, solely for interoperability (an
// accurate material preview). They are not original EchoConstruct work and this file is excluded from
// EchoConstruct's MIT licence. All rights belong to their respective owners (Echo VR's developer and publisher); no
// ownership is claimed, EchoConstruct is not affiliated with or endorsed by them, and the adapted parts will be
// removed on a rights holder's request. See NOTICE and LICENSE.
// The game's hi-quality bloom chain (bloom.flags bit 0, set on every stock level whose bloom is
// visible), read out of the shipped shaders and RenderBloom:
//
//     fs_bloom e000       HDR scene  -> S/2   2x2 gather, clamp [0, 1e4], x exp2(ev - bloom_exposure), floor 1e-4
//     fs_downsample e000  S/2        -> S/4   one bilinear tap
//     gaussianblur_h/_v   S/4 in place, bluriterations x (H, V), 17 taps, sigma = bloom.hiqualityspread
//     fs_downsample e000  S/4        -> S/2   one bilinear tap, overwriting the S/2 target
//
// With bit 0 clear RenderBloom runs the other chain instead, the one RenderBloom's initialiser
// builds as "Bloom Threshold" .. "Bloom Upscale":
//
//     fs_bloom e000        HDR scene -> S/2 k_bloom_src        as above
//     fs_downsample e000   S/2 -> S/4 k_bloom_downscale        as above
//     fs_kawaseblur e000   5 passes ping-ponging k_bloom_downscale and k_bloom_upscale (S/4),
//                          offsets 0, 1, 2, 2, 3; repeated per two bluriterations (see the caller)
//     fs_downsample e000   S/4 k_bloom_upscale -> S/2 k_bloom_map
//
// The tonemap (resolve.hlsl) then adds k_bloom_magnitude x a bilinear tap of the S/2 map. Every
// target is R11G11B10_FLOAT, as the engine's are, so each pass quantises where the engine's does.
// The blur is the engine's compute kernel run as a pixel shader: the same clamped integer loads and
// the same weights, one output texel per invocation.

Texture2D<float4> bloom_source : register(t0);
SamplerState      linear_clamp : register(s0);

cbuffer Bloom : register(b0) {
    float4 weights[5];   // the 17 Gaussian weights, normalised to sum 1; lanes 17-19 unused
    int2   axis;         // (1,0) horizontal, (0,1) vertical
    float  source_scale; // fs_bloom: exp2(k_exposure + k_exposure_offset - k_bloom_exposure)
    float  kawase_offset; // fs_kawaseblur: the pass's tap offset in texels
};

struct FSOut {
    float4 pos : SV_Position;
    float2 uv  : TEXCOORD0;
};

// fs_bloom_e000_PS.ll :400-562. Gather at the S/2 pixel centre lands on the shared corner of a
// 2x2 block of the full-resolution scene, so the four texels are exactly that block.
float4 ps_bloom_threshold(FSOut i) : SV_Target0 {
    const float4 r = bloom_source.GatherRed(linear_clamp, i.uv);
    const float4 g = bloom_source.GatherGreen(linear_clamp, i.uv);
    const float4 b = bloom_source.GatherBlue(linear_clamp, i.uv);
    float3 sum = 0.0f;
    [unroll] for (int k = 0; k < 4; ++k) {
        float3 t = float3(r[k], g[k], b[k]);
        t = select(isinf(t), 1.0e4f, t);            // :420-425
        t = min(max(t, 0.0f), 1.0e4f);              // :426-431, NaN -> 0 as DXIL FMax does
        sum += max(source_scale * t, 1.0e-4f);      // :448-453
    }
    return float4(sum * 0.25f, 1.0f);
}

// fs_downsample_e000_PS.ll :166-191, with k_vp_fraction = 1: the tap is clamped to the centre of the
// last texel so the bilinear footprint never leaves the source.
float4 ps_bloom_resample(FSOut i) : SV_Target0 {
    float2 size;
    bloom_source.GetDimensions(size.x, size.y);
    const float2 last_centre = (floor(size) - 0.5f) / size;
    return bloom_source.Sample(linear_clamp, min(i.uv, last_centre));
}

// gaussianblur_h / gaussianblur_v: out[x] = sum_k w[k] src[clamp(x + k - 8, 0, size - 1)] along one axis.
float4 ps_bloom_blur(FSOut i) : SV_Target0 {
    int2 size;
    bloom_source.GetDimensions(size.x, size.y);
    const int2 at = int2(i.pos.xy);
    float3 sum = 0.0f;
    [unroll] for (int k = 0; k < 17; ++k) {
        const int2 tap = clamp(at + axis * (k - 8), int2(0, 0), size - 1);
        sum += weights[k >> 2][k & 3] * bloom_source.Load(int3(tap, 0)).rgb;
    }
    return float4(sum, sum.r);
}

// fs_kawaseblur_e000_PS.ll :204-250, with k_vp_fraction = 1: four bilinear taps at +-(offset + 0.5)
// texels diagonally around the pixel, each clamped to the centre of the last texel, averaged.
float4 ps_bloom_kawase(FSOut i) : SV_Target0 {
    float2 size;
    bloom_source.GetDimensions(size.x, size.y);
    const float2 inv_size = 1.0f / size;
    const float  reach = kawase_offset + 0.5f;
    const float2 last_centre = size - 0.5f;
    const float2 lo = min(i.pos.xy - reach, last_centre) * inv_size;
    const float2 hi = min(i.pos.xy + reach, last_centre) * inv_size;
    float3 sum = bloom_source.SampleLevel(linear_clamp, lo, 0).rgb;
    sum += bloom_source.SampleLevel(linear_clamp, float2(hi.x, lo.y), 0).rgb;
    sum += bloom_source.SampleLevel(linear_clamp, float2(lo.x, hi.y), 0).rgb;
    sum += bloom_source.SampleLevel(linear_clamp, hi, 0).rgb;
    return float4(sum * 0.25f, 1.0f);
}
