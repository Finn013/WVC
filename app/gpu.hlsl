// WVC 0.18: shaders of the GPU compositor (gpu.cpp). Compiled at build time by fxc (vs_4_0 / ps_4_0, so any
// Direct3D 11 card down to feature level 10.0 runs them). One pixel shader, the mode comes in the constant buffer.
//  0 picture (opaque source) * mask * opacity, premultiplied output (blend ONE, INV_SRC_ALPHA)
//  1 picture with premultiplied alpha (logo, text, cursor) * mask * opacity
//  2 solid colour * mask * opacity (outline under a source)
//  3 checkerboard (Properties preview background)
//  4 output stage: canvas, and inside the output shape's box the mask mixes in the background (colour / texture)
//  5 7-tap box blur along gBlur.xy (blurred background)
//  6 NV12 -> RGB (t0 = Y, t1 = UV), pixel exact
//  7 YUY2 -> RGB (t0 = packed Y0 U Y1 V), pixel exact

cbuffer Params : register(b0)
{
    float4 gColor;    // mode 2/4: colour; mode 6/7: x ky, y yoff, z rv, w gu (x 1/1024)
    float4 gStep;     // uv step per output pixel: xy along x, zw along y (taps of the antialiased sample)
    float4 gBlur;     // mode 5: xy = one texel along the blur direction
    float4 gYuv2;     // mode 6/7: x gv, y bu (x 1/1024)
    float gOpacity;
    int gMode;
    int gTaps;        // 1 = one bilinear sample; N = N x N bilinear samples over the pixel's footprint
    int gUseMask;
    int gBgTex;       // mode 4: 1 = background from t2, 0 = gColor
    float gCell;      // mode 3: checker cell, px
    float2 gPad;
};

Texture2D t0 : register(t0);
Texture2D t1 : register(t1);
Texture2D t2 : register(t2);
SamplerState sLin : register(s0);

struct VSIn
{
    float2 pos : POSITION;
    float2 uv : TEXCOORD0;
    float2 muv : TEXCOORD1;
};

struct PSIn
{
    float4 pos : SV_Position;
    float2 uv : TEXCOORD0;
    float2 muv : TEXCOORD1;
};

PSIn VSMain(VSIn i)
{
    PSIn o;
    o.pos = float4(i.pos, 0.0, 1.0);
    o.uv = i.uv;
    o.muv = i.muv;
    return o;
}

float4 SampleAA(float2 uv)
{
    if (gTaps <= 1)
        return t0.SampleLevel(sLin, uv, 0);
    float4 acc = float4(0.0, 0.0, 0.0, 0.0);
    float inv = 1.0 / (float)gTaps;
    [loop] for (int j = 0; j < gTaps; ++j)
    {
        [loop] for (int i = 0; i < gTaps; ++i)
        {
            float2 o = gStep.xy * (((float)i + 0.5) * inv - 0.5) + gStep.zw * (((float)j + 0.5) * inv - 0.5);
            acc += t0.SampleLevel(sLin, uv + o, 0);
        }
    }
    return acc * (inv * inv);
}

float3 YuvToRgb(float y, float u, float v)
{
    float yy = gColor.x * (y - gColor.y);
    float3 c = float3(yy + gColor.z * v, yy + gColor.w * u + gYuv2.x * v, yy + gYuv2.y * u);
    return saturate(c / 255.0);
}

float4 PSMain(PSIn i) : SV_Target
{
    float m = gOpacity;
    if (gMode <= 2 && gUseMask != 0)
        m *= t1.SampleLevel(sLin, i.muv, 0).r;
    if (gMode == 0)
    {
        float3 c = SampleAA(i.uv).rgb;
        return float4(c * m, m);
    }
    if (gMode == 1)
        return SampleAA(i.uv) * m;
    if (gMode == 2)
        return float4(gColor.rgb * m, m);
    if (gMode == 3)
    {
        int2 c = int2(floor(i.pos.xy / gCell));
        float g = ((c.x + c.y) & 1) != 0 ? (150.0 / 255.0) : (204.0 / 255.0);
        return float4(g, g, g, 1.0);
    }
    if (gMode == 4)
    {
        float3 c = SampleAA(i.uv).rgb;
        if (gUseMask != 0 && i.muv.x >= 0.0 && i.muv.y >= 0.0 && i.muv.x <= 1.0 && i.muv.y <= 1.0)
        {
            float a = t1.SampleLevel(sLin, i.muv, 0).r;
            float3 bg = gColor.rgb;
            if (gBgTex != 0)
                bg = t2.SampleLevel(sLin, i.muv, 0).rgb;
            c = lerp(bg, c, a);
        }
        return float4(c, 1.0);
    }
    if (gMode == 5)
    {
        float3 acc = float3(0.0, 0.0, 0.0);
        [unroll] for (int k = -3; k <= 3; ++k)
            acc += t0.SampleLevel(sLin, i.uv + gBlur.xy * (float)k, 0).rgb;
        return float4(acc / 7.0, 1.0);
    }
    int2 p = int2(i.pos.xy);
    if (gMode == 6)
    {
        float y = t0.Load(int3(p, 0)).r * 255.0;
        float2 uv = t1.Load(int3(p / 2, 0)).rg * 255.0 - 128.0;
        return float4(YuvToRgb(y, uv.x, uv.y), 1.0);
    }
    float4 q = t0.Load(int3(p.x / 2, p.y, 0)) * 255.0;
    float y2 = (p.x & 1) != 0 ? q.b : q.r;
    return float4(YuvToRgb(y2, q.g - 128.0, q.a - 128.0), 1.0);
}
