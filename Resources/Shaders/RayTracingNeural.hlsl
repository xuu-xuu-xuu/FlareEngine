// FlareEngine 纯原生 SM 6.5 HLSL 1/8 分辨率融合 ConvNeXt (DW3x3 + PW1x1 + 空洞感受野 + 残差) + 共享内存邻域瓦片缓存
//   - 零 DirectML / 零外部 DLL，跨 NVIDIA / AMD / Intel 通用；
//   - 全部权重仅占 11.1 KiB（709 / 1024 Half8），所有 wData[imm] 索引均为编译期常量立即数；
//   - 全部中间特征读写使用真 128-bit Load4 / Store4，避免 DXC 将 Load<Half8> 降级为 8 次标量 16-bit 访存；
//   - CSApplyNeuralKernel (18x18) 与 CSApplyVisNeural (14x14) 共享内存缓存邻域几何与光照，滤波循环内零全局纹理读取！

struct Half8
{
    float16_t4 a;
    float16_t4 b;
};

cbuffer RayTracingConstants : register(b0, space0)
{
    column_major float4x4 rtViewFromWorld;
    column_major float4x4 rtClipFromView;
    column_major float4x4 rtViewFromClip;
    column_major float4x4 rtWorldFromView;
    column_major float4x4 rtPreviousClipFromWorld;
    float4 rtViewport;          // x=宽, y=高, z=1/宽, w=1/高
    float4 rtHalfViewport;      // x=半宽, y=半高, z=1/半宽, w=1/半高
    float4 rtVisViewport;       // x=可见性宽, y=可见性高, z=1/可见性宽, w=1/可见性高
    float4 rtSunDirection;
    float4 rtSunRadiance;
    float4 rtSkyZenith;
    float4 rtSkyHorizon;
    float4 rtSkyGround;
    float4 rtStrengths;
    float4 rtTracingParams;
    float4 rtTemporalParams;
    uint4 rtFlags;              // x=帧号, y=阴影启用, z=AO启用
    uint4 rtIndirectFlags;
    uint4 rtExtraFlags;         // x=denoiserMode, y=captureFlags, z=visScale, w=cacheFrame
};

cbuffer NeuralDispatchConstants : register(b1, space0)
{
    uint4 neuralDims;           // x=evenQuarterW, y=evenQuarterH, z=eighthW, w=eighthH
    uint4 neuralFlags;          // x=indOutChannels(26), y=enableAniso(0/1), z=enableTempGate(0/1), w=visEnabled(0/1)
};

// 全量 SENN2 1/8 分辨率 ConvNeXt FP16 权重与偏置（共使用 709 / 1024 Half8 = 11,344 B）：
//   Stage2 (24ch): Stem(0/192), Dw1(195/222), Pw1(225/297), Dw2(300/327), Pw2(330/402), Dw3(405/432), Head(435/531)
//   Stage1 (16ch): VisStem(535/599), VisDw1(601/619), VisPw1(621/653), VisDw2(655/673), VisHead(675/707)
cbuffer NeuralWeights : register(b2, space0)
{
    Half8 wData[1024];
};

Texture2D<float>  sceneDepth      : register(t0, space0);
Texture2D<float2> sceneNormal     : register(t1, space0);
Texture2D<float4> sceneMaterial   : register(t2, space0);
Texture2D<float4> texHistA        : register(t3, space0); // Stage2: specHist | Stage1: visHist
Texture2D<float4> texHistB        : register(t4, space0); // Stage2: giHist   | Stage1: visMoments
Texture2D<float2> texHitHist      : register(t5, space0); // Stage2: hitDistHist
Texture2D<float4> texMoments      : register(t6, space0); // Stage2: indirectMoments
Texture2D<float4> texRawA         : register(t7, space0); // Stage2: specRaw
Texture2D<float4> texRawB         : register(t8, space0); // Stage2: giRaw
Texture2D<float2> texHitRaw       : register(t9, space0); // Stage2: hitDistRaw
ByteAddressBuffer featInBuf       : register(t10, space0);

RWByteAddressBuffer featOutBuf    : register(u0, space0);
RWTexture2D<float4> outTexA       : register(u1, space0); // Stage2: specPing[0]
RWTexture2D<float4> outTexB       : register(u2, space0); // Stage2: giPing[0]
RWTexture2D<float2> outVisFinal   : register(u3, space0); // Stage1: visibility (RG16F full-res)

static const uint OffIndStemW = 0u,   OffIndStemB = 192u;
static const uint OffIndDw1W  = 195u, OffIndDw1B  = 222u;
static const uint OffIndPw1W  = 225u, OffIndPw1B  = 297u;
static const uint OffIndDw2W  = 300u, OffIndDw2B  = 327u;
static const uint OffIndPw2W  = 330u, OffIndPw2B  = 402u;
static const uint OffIndDw3W  = 405u, OffIndDw3B  = 432u;
static const uint OffIndHeadW = 435u, OffIndHeadB = 531u;

static const uint OffVisStemW = 535u, OffVisStemB = 599u;
static const uint OffVisDw1W  = 601u, OffVisDw1B  = 619u;
static const uint OffVisPw1W  = 621u, OffVisPw1B  = 653u;
static const uint OffVisDw2W  = 655u, OffVisDw2B  = 673u;
static const uint OffVisHeadW = 675u, OffVisHeadB = 707u;

float3 SafeUnit(float3 v, float3 fallback)
{
    float lenSq = dot(v, v);
    return lenSq > 1e-10 ? v * rsqrt(lenSq) : fallback;
}

float3 DecodeOctNormal(float2 packed)
{
    float3 n = float3(packed, 1.0 - abs(packed.x) - abs(packed.y));
    if (n.z < 0.0)
        n.xy = (1.0 - abs(n.yx)) * float2(n.x < 0.0 ? -1.0 : 1.0, n.y < 0.0 ? -1.0 : 1.0);
    return SafeUnit(n, float3(0.0, 1.0, 0.0));
}

int2 HalfToFullPixel(int2 halfPixel, uint frameIdx)
{
    int2 scale = max(int2(1, 1), int2(round(rtViewport.xy * rtHalfViewport.zw)));
    uint phase = ((rtExtraFlags.y & 1u) != 0u) ? ((rtExtraFlags.y >> 2u) & 3u) : (frameIdx & 3u);
    int2 sub = int2(int(phase & 1u), int((phase >> 1u) & 1u));
    if (scale.x >= 4) sub *= 2;
    return min(halfPixel * scale + sub, int2(rtViewport.xy) - 1);
}

float SignedLog1p(float x)
{
    return (x < 0.0 ? -1.0 : 1.0) * log(1.0 + abs(x));
}

float Sigmoid(float x)
{
    return 1.0 / (1.0 + exp(-clamp(x, -20.0, 20.0)));
}

Half8 ZeroHalf8()
{
    Half8 z;
    z.a = float16_t4(0.0, 0.0, 0.0, 0.0);
    z.b = float16_t4(0.0, 0.0, 0.0, 0.0);
    return z;
}

uint Pack2Half(float16_t lo, float16_t hi)
{
    return uint(asuint16(lo)) | (uint(asuint16(hi)) << 16u);
}

uint4 PackHalf8ToUint4(Half8 h)
{
    return uint4(Pack2Half(h.a.x, h.a.y), Pack2Half(h.a.z, h.a.w),
                 Pack2Half(h.b.x, h.b.y), Pack2Half(h.b.z, h.b.w));
}

Half8 UnpackUint4ToHalf8(uint4 u)
{
    Half8 h;
    h.a = float16_t4(asfloat16(uint16_t(u.x & 0xFFFFu)), asfloat16(uint16_t(u.x >> 16u)),
                     asfloat16(uint16_t(u.y & 0xFFFFu)), asfloat16(uint16_t(u.y >> 16u)));
    h.b = float16_t4(asfloat16(uint16_t(u.z & 0xFFFFu)), asfloat16(uint16_t(u.z >> 16u)),
                     asfloat16(uint16_t(u.w & 0xFFFFu)), asfloat16(uint16_t(u.w >> 16u)));
    return h;
}

Half8 LoadHalf8Buf(uint byteOffset)
{
    return UnpackUint4ToHalf8(featInBuf.Load4(byteOffset));
}

void StoreHalf8Buf(uint byteOffset, Half8 val)
{
    featOutBuf.Store4(byteOffset, PackHalf8ToUint4(val));
}

Half8 LeakyRelu8(Half8 x)
{
    Half8 r;
    r.a = max(x.a, x.a * float16_t(0.1));
    r.b = max(x.b, x.b * float16_t(0.1));
    return r;
}

Half8 AddHalf8(Half8 x, Half8 y)
{
    Half8 r;
    r.a = x.a + y.a;
    r.b = x.b + y.b;
    return r;
}

Half8 MadHalf8(Half8 x, Half8 w, Half8 acc)
{
    Half8 r;
    r.a = mad(x.a, w.a, acc.a);
    r.b = mad(x.b, w.b, acc.b);
    return r;
}

void MadScalarTo24(float16_t s, uint wBase, inout Half8 y0, inout Half8 y1, inout Half8 y2)
{
    Half8 w0 = wData[wBase + 0u]; y0.a = mad(s, w0.a, y0.a); y0.b = mad(s, w0.b, y0.b);
    Half8 w1 = wData[wBase + 1u]; y1.a = mad(s, w1.a, y1.a); y1.b = mad(s, w1.b, y1.b);
    Half8 w2 = wData[wBase + 2u]; y2.a = mad(s, w2.a, y2.a); y2.b = mad(s, w2.b, y2.b);
}

void Accum8To24(Half8 x, uint wBase, inout Half8 y0, inout Half8 y1, inout Half8 y2)
{
    MadScalarTo24(x.a.x, wBase + 0u,  y0, y1, y2);
    MadScalarTo24(x.a.y, wBase + 3u,  y0, y1, y2);
    MadScalarTo24(x.a.z, wBase + 6u,  y0, y1, y2);
    MadScalarTo24(x.a.w, wBase + 9u,  y0, y1, y2);
    MadScalarTo24(x.b.x, wBase + 12u, y0, y1, y2);
    MadScalarTo24(x.b.y, wBase + 15u, y0, y1, y2);
    MadScalarTo24(x.b.z, wBase + 18u, y0, y1, y2);
    MadScalarTo24(x.b.w, wBase + 21u, y0, y1, y2);
}

void MadScalarTo32(float16_t s, uint wBase, inout Half8 y0, inout Half8 y1, inout Half8 y2, inout Half8 y3)
{
    Half8 w0 = wData[wBase + 0u]; y0.a = mad(s, w0.a, y0.a); y0.b = mad(s, w0.b, y0.b);
    Half8 w1 = wData[wBase + 1u]; y1.a = mad(s, w1.a, y1.a); y1.b = mad(s, w1.b, y1.b);
    Half8 w2 = wData[wBase + 2u]; y2.a = mad(s, w2.a, y2.a); y2.b = mad(s, w2.b, y2.b);
    Half8 w3 = wData[wBase + 3u]; y3.a = mad(s, w3.a, y3.a); y3.b = mad(s, w3.b, y3.b);
}

void Accum8To32(Half8 x, uint wBase, inout Half8 y0, inout Half8 y1, inout Half8 y2, inout Half8 y3)
{
    MadScalarTo32(x.a.x, wBase + 0u,  y0, y1, y2, y3);
    MadScalarTo32(x.a.y, wBase + 4u,  y0, y1, y2, y3);
    MadScalarTo32(x.a.z, wBase + 8u,  y0, y1, y2, y3);
    MadScalarTo32(x.a.w, wBase + 12u, y0, y1, y2, y3);
    MadScalarTo32(x.b.x, wBase + 16u, y0, y1, y2, y3);
    MadScalarTo32(x.b.y, wBase + 20u, y0, y1, y2, y3);
    MadScalarTo32(x.b.z, wBase + 24u, y0, y1, y2, y3);
    MadScalarTo32(x.b.w, wBase + 28u, y0, y1, y2, y3);
}

void MadScalarTo16(float16_t s, uint wBase, inout Half8 y0, inout Half8 y1)
{
    Half8 w0 = wData[wBase + 0u]; y0.a = mad(s, w0.a, y0.a); y0.b = mad(s, w0.b, y0.b);
    Half8 w1 = wData[wBase + 1u]; y1.a = mad(s, w1.a, y1.a); y1.b = mad(s, w1.b, y1.b);
}

void Accum8To16(Half8 x, uint wBase, inout Half8 y0, inout Half8 y1)
{
    MadScalarTo16(x.a.x, wBase + 0u,  y0, y1);
    MadScalarTo16(x.a.y, wBase + 2u,  y0, y1);
    MadScalarTo16(x.a.z, wBase + 4u,  y0, y1);
    MadScalarTo16(x.a.w, wBase + 6u,  y0, y1);
    MadScalarTo16(x.b.x, wBase + 8u,  y0, y1);
    MadScalarTo16(x.b.y, wBase + 10u, y0, y1);
    MadScalarTo16(x.b.z, wBase + 12u, y0, y1);
    MadScalarTo16(x.b.w, wBase + 14u, y0, y1);
}

float ComputeScreenMotionSpeed(int2 fullPx)
{
    float depth = sceneDepth.Load(int3(fullPx, 0));
    if (depth >= 1.0) return 0.0;
    float2 uv = (float2(fullPx) + 0.5) * rtViewport.zw;
    float4 clipPos = float4(uv * float2(2.0, -2.0) + float2(-1.0, 1.0), depth, 1.0);
    float4 viewPos = mul(rtViewFromClip, clipPos);
    float3 vp = viewPos.xyz / (abs(viewPos.w) > 1e-8 ? viewPos.w : 1e-8);
    float3 wp = mul(rtWorldFromView, float4(vp, 1.0)).xyz;
    float4 prevClip = mul(rtPreviousClipFromWorld, float4(wp, 1.0));
    if (prevClip.w <= 1e-6) return 1.0;
    float2 prevUv = prevClip.xy / prevClip.w * float2(0.5, -0.5) + 0.5;
    if (any(prevUv < 0.0) || any(prevUv >= 1.0)) return 1.0;
    return saturate(length(uv - prevUv) * 20.0);
}

// 对半屏 2x2 块执行有效像素平均汇聚（与 PyTorch F.avg_pool2d(x*v)/avg_pool2d(v) 完全一致）
void GatherIndQuarter16(int2 qCoord, int2 halfExtent, bool useMotion, out Half8 f0, out Half8 f1)
{
    float4 s0 = 0.0, s1 = 0.0, s2 = 0.0, s3 = 0.0;
    float wCnt = 0.0;
    int2 hBase = qCoord * 2;
    [unroll] for (int oy = 0; oy <= 1; ++oy)
    {
        [unroll] for (int ox = 0; ox <= 1; ++ox)
        {
            int2 srcHalf = min(hBase + int2(ox, oy), halfExtent - 1);
            float4 sHist = texHistA.Load(int3(srcHalf, 0));
            float viewDist = sHist.w;
            if (viewDist <= 0.0) continue;

            float4 gHist = texHistB.Load(int3(srcHalf, 0));
            float2 hitT = max(0.0, texHitHist.Load(int3(srcHalf, 0)));
            float4 mom = texMoments.Load(int3(srcHalf, 0));

            int2 fullPx = HalfToFullPixel(srcHalf, rtFlags.x);
            float3 worldN = DecodeOctNormal(sceneNormal.Load(int3(fullPx, 0)));
            float3 viewN = SafeUnit(mul((float3x3)rtViewFromWorld, worldN), float3(0.0, 0.0, 1.0));
            float matA = sceneMaterial.Load(int3(fullPx, 0)).a;
            uint code = matA >= 0.0 ? uint(round(matA)) : 16u;
            float rough = max(0.045, float(code % 32u) / 31.0);

            float c14 = 0.0, c15 = 0.0;
            if (useMotion)
            {
                c14 = ComputeScreenMotionSpeed(fullPx);
                float2 rawHit = max(0.0, texHitRaw.Load(int3(srcHalf, 0)));
                c15 = saturate(length(rawHit - hitT) / (viewDist + 0.1));
            }

            s0 += float4(log(1.0 + max(0.0, gHist.r)), log(1.0 + max(0.0, gHist.g)),
                         log(1.0 + max(0.0, gHist.b)), SignedLog1p(sHist.r));
            s1 += float4(SignedLog1p(sHist.g), SignedLog1p(sHist.b), log(1.0 + viewDist), viewN.x);
            s2 += float4(viewN.y, viewN.z, hitT.y / (hitT.y + viewDist + 1e-4), hitT.x / (hitT.x + viewDist + 1e-4));
            s3 += float4(rough, saturate(mom.z / 24.0), c14, c15);
            wCnt += 1.0;
        }
    }
    if (wCnt < 0.5)
    {
        f0 = ZeroHalf8();
        f1 = ZeroHalf8();
        return;
    }
    float invC = 1.0 / wCnt;
    f0.a = float16_t4(s0 * invC);
    f0.b = float16_t4(s1 * invC);
    f1.a = float16_t4(s2 * invC);
    f1.b = float16_t4(s3 * invC);
}

// ============================================================================
// 阶段 2 间接光：1/8 分辨率 (240x135) 24ch ConvNeXt（CSIndConv0..3）
// ============================================================================

[numthreads(8, 8, 1)]
void CSIndConv0(uint3 dispatchId : SV_DispatchThreadID)
{
    int ex = int(dispatchId.x);
    int ey = int(dispatchId.y);
    int eW = int(neuralDims.z);
    int eH = int(neuralDims.w);
    if (ex >= eW || ey >= eH) return;

    int2 halfExtent = int2(rtHalfViewport.xy);
    bool useMotion = (neuralFlags.z != 0u);

    Half8 y0 = wData[OffIndStemB + 0u];
    Half8 y1 = wData[OffIndStemB + 1u];
    Half8 y2 = wData[OffIndStemB + 2u];

    [unroll] for (uint ky = 0u; ky < 2u; ++ky)
    {
        [unroll] for (uint kx = 0u; kx < 2u; ++kx)
        {
            Half8 f0, f1;
            GatherIndQuarter16(int2(ex * 2 + int(kx), ey * 2 + int(ky)), halfExtent, useMotion, f0, f1);
            uint wTap = OffIndStemW + (ky * 2u + kx) * 48u; // 16 * 3 Half8
            Accum8To24(f0, wTap + 0u,  y0, y1, y2);
            Accum8To24(f1, wTap + 24u, y0, y1, y2);
        }
    }

    uint outByte = (uint(ey) * uint(eW) + uint(ex)) * 48u; // 24 FP16 = 48B (16B 对齐)
    StoreHalf8Buf(outByte + 0u,  LeakyRelu8(y0));
    StoreHalf8Buf(outByte + 16u, LeakyRelu8(y1));
    StoreHalf8Buf(outByte + 32u, LeakyRelu8(y2));
}

groupshared Half8 gsTile24[144][3]; // 12x12 × 24 FP16 (6.75 KiB)

[numthreads(8, 8, 1)]
void CSIndConv1(uint3 groupId : SV_GroupID, uint3 localId : SV_GroupThreadID, uint tid : SV_GroupIndex)
{
    int eW = int(neuralDims.z);
    int eH = int(neuralDims.w);
    int baseX = int(groupId.x) * 8 - 1;
    int baseY = int(groupId.y) * 8 - 1;

    for (uint idx = tid; idx < 100u; idx += 64u)
    {
        int ix = baseX + int(idx % 10u);
        int iy = baseY + int(idx / 10u);
        if (ix < 0 || ix >= eW || iy < 0 || iy >= eH)
        {
            gsTile24[idx][0] = ZeroHalf8(); gsTile24[idx][1] = ZeroHalf8(); gsTile24[idx][2] = ZeroHalf8();
        }
        else
        {
            uint bOff = (uint(iy) * uint(eW) + uint(ix)) * 48u;
            gsTile24[idx][0] = LoadHalf8Buf(bOff + 0u);
            gsTile24[idx][1] = LoadHalf8Buf(bOff + 16u);
            gsTile24[idx][2] = LoadHalf8Buf(bOff + 32u);
        }
    }
    GroupMemoryBarrierWithGroupSync();

    int ex = int(groupId.x) * 8 + int(localId.x);
    int ey = int(groupId.y) * 8 + int(localId.y);
    if (ex >= eW || ey >= eH) return;

    Half8 d0 = wData[OffIndDw1B + 0u];
    Half8 d1 = wData[OffIndDw1B + 1u];
    Half8 d2 = wData[OffIndDw1B + 2u];
    [unroll] for (uint ky = 0u; ky < 3u; ++ky)
    {
        [unroll] for (uint kx = 0u; kx < 3u; ++kx)
        {
            uint sIdx = (localId.y + ky) * 10u + (localId.x + kx);
            uint wOff = OffIndDw1W + (ky * 3u + kx) * 3u;
            d0 = MadHalf8(gsTile24[sIdx][0], wData[wOff + 0u], d0);
            d1 = MadHalf8(gsTile24[sIdx][1], wData[wOff + 1u], d1);
            d2 = MadHalf8(gsTile24[sIdx][2], wData[wOff + 2u], d2);
        }
    }
    d0 = LeakyRelu8(d0); d1 = LeakyRelu8(d1); d2 = LeakyRelu8(d2);

    Half8 y0 = wData[OffIndPw1B + 0u];
    Half8 y1 = wData[OffIndPw1B + 1u];
    Half8 y2 = wData[OffIndPw1B + 2u];
    Accum8To24(d0, OffIndPw1W + 0u,  y0, y1, y2);
    Accum8To24(d1, OffIndPw1W + 24u, y0, y1, y2);
    Accum8To24(d2, OffIndPw1W + 48u, y0, y1, y2);

    uint cIdx = (localId.y + 1u) * 10u + (localId.x + 1u);
    uint outByte = (uint(ey) * uint(eW) + uint(ex)) * 48u;
    StoreHalf8Buf(outByte + 0u,  AddHalf8(LeakyRelu8(y0), gsTile24[cIdx][0]));
    StoreHalf8Buf(outByte + 16u, AddHalf8(LeakyRelu8(y1), gsTile24[cIdx][1]));
    StoreHalf8Buf(outByte + 32u, AddHalf8(LeakyRelu8(y2), gsTile24[cIdx][2]));
}

[numthreads(8, 8, 1)]
void CSIndConv2(uint3 groupId : SV_GroupID, uint3 localId : SV_GroupThreadID, uint tid : SV_GroupIndex)
{
    int eW = int(neuralDims.z);
    int eH = int(neuralDims.w);
    int baseX = int(groupId.x) * 8 - 2;
    int baseY = int(groupId.y) * 8 - 2;

    for (uint idx = tid; idx < 144u; idx += 64u)
    {
        int ix = baseX + int(idx % 12u);
        int iy = baseY + int(idx / 12u);
        if (ix < 0 || ix >= eW || iy < 0 || iy >= eH)
        {
            gsTile24[idx][0] = ZeroHalf8(); gsTile24[idx][1] = ZeroHalf8(); gsTile24[idx][2] = ZeroHalf8();
        }
        else
        {
            uint bOff = (uint(iy) * uint(eW) + uint(ix)) * 48u;
            gsTile24[idx][0] = LoadHalf8Buf(bOff + 0u);
            gsTile24[idx][1] = LoadHalf8Buf(bOff + 16u);
            gsTile24[idx][2] = LoadHalf8Buf(bOff + 32u);
        }
    }
    GroupMemoryBarrierWithGroupSync();

    int ex = int(groupId.x) * 8 + int(localId.x);
    int ey = int(groupId.y) * 8 + int(localId.y);
    if (ex >= eW || ey >= eH) return;

    Half8 d0 = wData[OffIndDw2B + 0u];
    Half8 d1 = wData[OffIndDw2B + 1u];
    Half8 d2 = wData[OffIndDw2B + 2u];
    [unroll] for (uint ky = 0u; ky < 3u; ++ky)
    {
        [unroll] for (uint kx = 0u; kx < 3u; ++kx)
        {
            uint sIdx = (localId.y + ky * 2u) * 12u + (localId.x + kx * 2u);
            uint wOff = OffIndDw2W + (ky * 3u + kx) * 3u;
            d0 = MadHalf8(gsTile24[sIdx][0], wData[wOff + 0u], d0);
            d1 = MadHalf8(gsTile24[sIdx][1], wData[wOff + 1u], d1);
            d2 = MadHalf8(gsTile24[sIdx][2], wData[wOff + 2u], d2);
        }
    }
    d0 = LeakyRelu8(d0); d1 = LeakyRelu8(d1); d2 = LeakyRelu8(d2);

    Half8 y0 = wData[OffIndPw2B + 0u];
    Half8 y1 = wData[OffIndPw2B + 1u];
    Half8 y2 = wData[OffIndPw2B + 2u];
    Accum8To24(d0, OffIndPw2W + 0u,  y0, y1, y2);
    Accum8To24(d1, OffIndPw2W + 24u, y0, y1, y2);
    Accum8To24(d2, OffIndPw2W + 48u, y0, y1, y2);

    uint cIdx = (localId.y + 2u) * 12u + (localId.x + 2u);
    uint outByte = (uint(ey) * uint(eW) + uint(ex)) * 48u;
    StoreHalf8Buf(outByte + 0u,  AddHalf8(LeakyRelu8(y0), gsTile24[cIdx][0]));
    StoreHalf8Buf(outByte + 16u, AddHalf8(LeakyRelu8(y1), gsTile24[cIdx][1]));
    StoreHalf8Buf(outByte + 32u, AddHalf8(LeakyRelu8(y2), gsTile24[cIdx][2]));
}

[numthreads(8, 8, 1)]
void CSIndConv3(uint3 groupId : SV_GroupID, uint3 localId : SV_GroupThreadID, uint tid : SV_GroupIndex)
{
    int eW = int(neuralDims.z);
    int eH = int(neuralDims.w);
    int baseX = int(groupId.x) * 8 - 1;
    int baseY = int(groupId.y) * 8 - 1;

    for (uint idx = tid; idx < 100u; idx += 64u)
    {
        int ix = baseX + int(idx % 10u);
        int iy = baseY + int(idx / 10u);
        if (ix < 0 || ix >= eW || iy < 0 || iy >= eH)
        {
            gsTile24[idx][0] = ZeroHalf8(); gsTile24[idx][1] = ZeroHalf8(); gsTile24[idx][2] = ZeroHalf8();
        }
        else
        {
            uint bOff = (uint(iy) * uint(eW) + uint(ix)) * 48u;
            gsTile24[idx][0] = LoadHalf8Buf(bOff + 0u);
            gsTile24[idx][1] = LoadHalf8Buf(bOff + 16u);
            gsTile24[idx][2] = LoadHalf8Buf(bOff + 32u);
        }
    }
    GroupMemoryBarrierWithGroupSync();

    int ex = int(groupId.x) * 8 + int(localId.x);
    int ey = int(groupId.y) * 8 + int(localId.y);
    if (ex >= eW || ey >= eH) return;

    Half8 d0 = wData[OffIndDw3B + 0u];
    Half8 d1 = wData[OffIndDw3B + 1u];
    Half8 d2 = wData[OffIndDw3B + 2u];
    [unroll] for (uint ky = 0u; ky < 3u; ++ky)
    {
        [unroll] for (uint kx = 0u; kx < 3u; ++kx)
        {
            uint sIdx = (localId.y + ky) * 10u + (localId.x + kx);
            uint wOff = OffIndDw3W + (ky * 3u + kx) * 3u;
            d0 = MadHalf8(gsTile24[sIdx][0], wData[wOff + 0u], d0);
            d1 = MadHalf8(gsTile24[sIdx][1], wData[wOff + 1u], d1);
            d2 = MadHalf8(gsTile24[sIdx][2], wData[wOff + 2u], d2);
        }
    }
    d0 = LeakyRelu8(d0); d1 = LeakyRelu8(d1); d2 = LeakyRelu8(d2);

    // Head: 24 -> 26 (补齐 32 = 4 Half8 = 64B 步长)
    Half8 y0 = wData[OffIndHeadB + 0u];
    Half8 y1 = wData[OffIndHeadB + 1u];
    Half8 y2 = wData[OffIndHeadB + 2u];
    Half8 y3 = wData[OffIndHeadB + 3u];
    Accum8To32(d0, OffIndHeadW + 0u,  y0, y1, y2, y3);
    Accum8To32(d1, OffIndHeadW + 32u, y0, y1, y2, y3);
    Accum8To32(d2, OffIndHeadW + 64u, y0, y1, y2, y3);

    uint outByte = (uint(ey) * uint(eW) + uint(ex)) * 64u;
    StoreHalf8Buf(outByte + 0u,  y0);
    StoreHalf8Buf(outByte + 16u, y1);
    StoreHalf8Buf(outByte + 32u, y2);
    StoreHalf8Buf(outByte + 48u, y3);
}

// ============================================================================
// 阶段 2 片上两级无孔洞滤波（3x3 预积分 + 13-tap GI / 9-tap GGX 各向异性 Spec + 死区 Raw 门控）
// ============================================================================

static const int2 GiOffsetsV2[13] = {
    int2(0, 0),
    int2(-1, 0), int2(1, 0), int2(0, -1), int2(0, 1),
    int2(-2, -2), int2(2, -2), int2(-2, 2), int2(2, 2),
    int2(-4, 0), int2(4, 0), int2(0, -4), int2(0, 4)
};

static const int2 SpecOffsets[9] = {
    int2(0, 0),
    int2(-1, 0), int2(1, 0), int2(0, -1), int2(0, 1),
    int2(-1, -1), int2(1, -1), int2(-1, 1), int2(1, 1)
};

groupshared Half8      gsIndLog[16][4]; // 4x4 八分屏核参数缓存 (1.0 KiB)
groupshared float      gsIndZ[324];     // 18x18 邻域深度 (1.27 KiB)
groupshared float16_t4 gsIndSpecN[324]; // 18x18 spec.rgb + octN.x (2.53 KiB)
groupshared float16_t4 gsIndGiN[324];   // 18x18 gi.rgb   + octN.y (2.53 KiB)
groupshared float16_t4 gsPreGi[256];    // 16x16 片上 3x3 双边预积分 GI (2.0 KiB)
groupshared float16_t4 gsPreSpec[256];  // 16x16 片上 3x3 双边预积分 Spec (2.0 KiB)

Half8 BilerpIndLog(uint i00, uint i10, uint i01, uint i11, uint g, float16_t wx, float16_t wy)
{
    Half8 a = gsIndLog[i00][g], b = gsIndLog[i10][g], c = gsIndLog[i01][g], d = gsIndLog[i11][g];
    Half8 r;
    r.a = lerp(lerp(a.a, b.a, wx), lerp(c.a, d.a, wx), wy);
    r.b = lerp(lerp(a.b, b.b, wx), lerp(c.b, d.b, wx), wy);
    return r;
}

[numthreads(8, 8, 1)]
void CSApplyNeuralKernel(uint3 groupId : SV_GroupID, uint3 localId : SV_GroupThreadID,
                         uint3 dispatchId : SV_DispatchThreadID, uint tid : SV_GroupIndex)
{
    int eW = int(neuralDims.z);
    int eH = int(neuralDims.w);
    float scaleX = float(eW) * rtHalfViewport.z;
    float scaleY = float(eH) * rtHalfViewport.w;
    int eBaseX = int(floor((float(groupId.x * 8u) + 0.5) * scaleX - 0.5));
    int eBaseY = int(floor((float(groupId.y * 8u) + 0.5) * scaleY - 0.5));

    if (tid < 16u)
    {
        int sx = int(tid & 3u);
        int sy = int(tid >> 2u);
        uint ex = uint(clamp(eBaseX + sx, 0, eW - 1));
        uint ey = uint(clamp(eBaseY + sy, 0, eH - 1));
        uint bOff = (ey * uint(eW) + ex) * 64u;
        gsIndLog[tid][0] = LoadHalf8Buf(bOff + 0u);
        gsIndLog[tid][1] = LoadHalf8Buf(bOff + 16u);
        gsIndLog[tid][2] = LoadHalf8Buf(bOff + 32u);
        gsIndLog[tid][3] = LoadHalf8Buf(bOff + 48u);
    }

    int2 halfExtent = int2(rtHalfViewport.xy);
    int2 fullMax = int2(rtViewport.xy) - 1;
    int2 fullScale = max(int2(1, 1), int2(round(rtViewport.xy * rtHalfViewport.zw)));
    uint subPhase = ((rtExtraFlags.y & 1u) != 0u) ? ((rtExtraFlags.y >> 2u) & 3u) : (rtFlags.x & 3u);
    int2 subOff = int2(int(subPhase & 1u), int((subPhase >> 1u) & 1u)) * (fullScale.x >= 4 ? 2 : 1);
    int2 baseHalf = int2(groupId.xy) * 8 - 5;
    for (uint idx = tid; idx < 324u; idx += 64u)
    {
        int lx = int(idx % 18u);
        int ly = int(idx / 18u);
        int2 q = clamp(baseHalf + int2(lx, ly), int2(0, 0), halfExtent - 1);
        float4 sp = texHistA.Load(int3(q, 0));
        gsIndZ[idx] = sp.w;
        if (sp.w > 0.0)
        {
            float3 gi = texHistB.Load(int3(q, 0)).rgb;
            float2 octN = sceneNormal.Load(int3(min(q * fullScale + subOff, fullMax), 0));
            gsIndSpecN[idx] = float16_t4(sp.rgb, octN.x);
            gsIndGiN[idx]   = float16_t4(gi,     octN.y);
        }
        else
        {
            gsIndSpecN[idx] = float16_t4(0.0, 0.0, 0.0, 0.0);
            gsIndGiN[idx]   = float16_t4(0.0, 0.0, 0.0, 0.0);
        }
    }
    GroupMemoryBarrierWithGroupSync();

    // Stage A: 片上 16x16 致密 3x3 双边预积分（全部 64 线程一致参与，严禁提前 return）
    for (uint pIdx = tid; pIdx < 256u; pIdx += 64u)
    {
        int rx = int(pIdx & 15u) + 1;
        int ry = int(pIdx >> 4u) + 1;
        uint rSlot = uint(ry * 18 + rx);
        float zp = gsIndZ[rSlot];
        if (zp <= 0.0)
        {
            gsPreGi[pIdx]   = float16_t4(0.0, 0.0, 0.0, 0.0);
            gsPreSpec[pIdx] = float16_t4(0.0, 0.0, 0.0, 0.0);
            continue;
        }
        float4 cSpN = float4(gsIndSpecN[rSlot]);
        float4 cGiN = float4(gsIndGiN[rSlot]);
        float3 np = DecodeOctNormal(float2(cSpN.w, cGiN.w));
        float sigZ = max(1e-4, zp * 0.03 + 0.03);
        float3 gAcc = cGiN.rgb;
        float3 sAcc = cSpN.rgb;
        float wAcc = 1.0;
        [unroll] for (int dy = -1; dy <= 1; ++dy)
        {
            [unroll] for (int dx = -1; dx <= 1; ++dx)
            {
                if (dx == 0 && dy == 0) continue;
                uint qSlot = uint((ry + dy) * 18 + (rx + dx));
                float zq = gsIndZ[qSlot];
                if (zq <= 0.0) continue;
                float4 qSpN = float4(gsIndSpecN[qSlot]);
                float4 qGiN = float4(gsIndGiN[qSlot]);
                float3 nq = DecodeOctNormal(float2(qSpN.w, qGiN.w));
                float dz = abs(zq - zp) / sigZ;
                float w = exp(-0.5 * dz * dz) * pow(saturate(dot(np, nq)), 16.0);
                gAcc += qGiN.rgb * w;
                sAcc += qSpN.rgb * w;
                wAcc += w;
            }
        }
        float invW = 1.0 / wAcc;
        gsPreGi[pIdx]   = float16_t4(gAcc * invW, 0.0);
        gsPreSpec[pIdx] = float16_t4(sAcc * invW, 0.0);
    }
    GroupMemoryBarrierWithGroupSync();

    int2 halfPixel = int2(dispatchId.xy);
    if (any(halfPixel >= halfExtent)) return;

    int cx = int(localId.x) + 5;
    int cy = int(localId.y) + 5;
    int px0 = int(localId.x) + 4;
    int py0 = int(localId.y) + 4;
    uint cSlot = uint(cy * 18 + cx);
    uint pCenter = uint(py0 * 16 + px0);
    float z0 = gsIndZ[cSlot];
    if (z0 <= 0.0)
    {
        outTexA[halfPixel] = 0.0;
        outTexB[halfPixel] = 0.0;
        return;
    }

    float4 cSpecN = float4(gsIndSpecN[cSlot]);
    float4 cGiN   = float4(gsIndGiN[cSlot]);
    float3 centerSpec = cSpecN.rgb;
    float3 centerPreGi = float3(gsPreGi[pCenter].rgb);
    float3 centerPreSp = float3(gsPreSpec[pCenter].rgb);
    float3 n0 = DecodeOctNormal(float2(cSpecN.w, cGiN.w));

    int2 fullPx0 = HalfToFullPixel(halfPixel, rtFlags.x);
    float matA = sceneMaterial.Load(int3(fullPx0, 0)).a;
    uint code = matA >= 0.0 ? uint(round(matA)) : 16u;
    float rough = max(0.045, float(code % 32u) / 31.0);

    float fx = (float(halfPixel.x) + 0.5) * scaleX - 0.5;
    float fy = (float(halfPixel.y) + 0.5) * scaleY - 0.5;
    int ix = int(floor(fx));
    int iy = int(floor(fy));
    float16_t wx = float16_t(fx - floor(fx));
    float16_t wy = float16_t(fy - floor(fy));
    uint lx0 = uint(clamp(ix - eBaseX, 0, 3));
    uint lx1 = uint(clamp(ix + 1 - eBaseX, 0, 3));
    uint ly0 = uint(clamp(iy - eBaseY, 0, 3));
    uint ly1 = uint(clamp(iy + 1 - eBaseY, 0, 3));
    uint i00 = ly0 * 4u + lx0, i10 = ly0 * 4u + lx1, i01 = ly1 * 4u + lx0, i11 = ly1 * 4u + lx1;

    Half8 lg0 = BilerpIndLog(i00, i10, i01, i11, 0u, wx, wy);
    Half8 lg1 = BilerpIndLog(i00, i10, i01, i11, 1u, wx, wy);
    Half8 lg2 = BilerpIndLog(i00, i10, i01, i11, 2u, wx, wy);
    Half8 lg3 = BilerpIndLog(i00, i10, i01, i11, 3u, wx, wy);

    float giGain = 0.80 + 0.50 * Sigmoid(float(lg1.b.x));
    float specGain = 0.80 + 0.50 * Sigmoid(float(lg2.b.y));
    float giEdgeScale = 0.5 + 3.5 * Sigmoid(float(lg2.b.z));
    float specEdgeScale = 0.5 + 3.5 * Sigmoid(float(lg2.b.w));
    bool useTempGate = (neuralFlags.z != 0u);
    bool useAniso = (neuralFlags.y != 0u);

    float giLogits[13];
    giLogits[0]  = 0.0;
    giLogits[1]  = clamp(float(lg0.a.x), -20.0, 20.0);
    giLogits[2]  = clamp(float(lg0.a.y), -20.0, 20.0);
    giLogits[3]  = clamp(float(lg0.a.z), -20.0, 20.0);
    giLogits[4]  = clamp(float(lg0.a.w), -20.0, 20.0);
    giLogits[5]  = clamp(float(lg0.b.x), -20.0, 20.0);
    giLogits[6]  = clamp(float(lg0.b.y), -20.0, 20.0);
    giLogits[7]  = clamp(float(lg0.b.z), -20.0, 20.0);
    giLogits[8]  = clamp(float(lg0.b.w), -20.0, 20.0);
    giLogits[9]  = clamp(float(lg1.a.x), -20.0, 20.0);
    giLogits[10] = clamp(float(lg1.a.y), -20.0, 20.0);
    giLogits[11] = clamp(float(lg1.a.z), -20.0, 20.0);
    giLogits[12] = clamp(float(lg1.a.w), -20.0, 20.0);
    float giMaxL = 0.0;
    [unroll] for (int i = 1; i < 13; ++i) giMaxL = max(giMaxL, giLogits[i]);
    float giExpSum = 0.0;
    [unroll] for (int i = 0; i < 13; ++i) { giLogits[i] = exp(giLogits[i] - giMaxL); giExpSum += giLogits[i]; }
    float invGiExp = 1.0 / max(1e-6, giExpSum);

    float sigmaZGi = max(1e-4, (z0 * 0.035 + 0.04) * giEdgeScale);
    float w0Gi = giLogits[0] * invGiExp + 1e-4;
    float3 giSum = centerPreGi * w0Gi;
    float giWSum = w0Gi;
    float minCrossCos = 1.0;

    [unroll] for (int idx = 1; idx < 13; ++idx)
    {
        int2 off = GiOffsetsV2[idx];
        uint tSlot = uint((cy + off.y) * 18 + (cx + off.x));
        float zTap = gsIndZ[tSlot];
        if (zTap <= 0.0) continue;
        float3 nTap = DecodeOctNormal(float2(float(gsIndSpecN[tSlot].w), float(gsIndGiN[tSlot].w)));
        float cosN = saturate(dot(n0, nTap));
        if (idx <= 4) minCrossCos = min(minCrossCos, cosN);
        float dz = abs(zTap - z0) / sigmaZGi;
        float wZ = exp(-0.5 * dz * dz);
        float wN = pow(cosN, 16.0);
        float w = (giLogits[idx] * invGiExp) * (wZ * wN);
        uint pTap = uint((py0 + off.y) * 16 + (px0 + off.x));
        giSum += float3(gsPreGi[pTap].rgb) * w;
        giWSum += w;
    }
    float3 histGiFiltered = giSum / max(1e-6, giWSum);
    if (useTempGate)
    {
        float rawMixGi = saturate((Sigmoid(-float(lg3.a.x) - 1.6) - 0.05) / 0.95);
        if (rawMixGi > 0.0)
        {
            float3 rAcc = texRawB.Load(int3(halfPixel, 0)).rgb;
            float rW = 1.0;
            [unroll] for (int dy = -1; dy <= 1; ++dy)
            {
                [unroll] for (int dx = -1; dx <= 1; ++dx)
                {
                    if (dx == 0 && dy == 0) continue;
                    uint qSlot = uint((cy + dy) * 18 + (cx + dx));
                    float zq = gsIndZ[qSlot];
                    if (zq <= 0.0) continue;
                    float3 nq = DecodeOctNormal(float2(float(gsIndSpecN[qSlot].w), float(gsIndGiN[qSlot].w)));
                    float dz = abs(zq - z0) / sigmaZGi;
                    float w = exp(-0.5 * dz * dz) * pow(saturate(dot(n0, nq)), 16.0);
                    int2 q = clamp(halfPixel + int2(dx, dy), int2(0, 0), halfExtent - 1);
                    rAcc += texRawB.Load(int3(q, 0)).rgb * w;
                    rW += w;
                }
            }
            histGiFiltered = lerp(histGiFiltered, rAcc / rW, rawMixGi);
        }
    }
    float3 finalGi = max(0.0, histGiFiltered * giGain);

    float3 finalSpec = centerSpec;
    if (rough >= 0.06)
    {
        float spLogits[9];
        spLogits[0] = 0.0;
        spLogits[1] = clamp(float(lg1.b.y), -20.0, 20.0);
        spLogits[2] = clamp(float(lg1.b.z), -20.0, 20.0);
        spLogits[3] = clamp(float(lg1.b.w), -20.0, 20.0);
        spLogits[4] = clamp(float(lg2.a.x), -20.0, 20.0);
        spLogits[5] = clamp(float(lg2.a.y), -20.0, 20.0);
        spLogits[6] = clamp(float(lg2.a.z), -20.0, 20.0);
        spLogits[7] = clamp(float(lg2.a.w), -20.0, 20.0);
        spLogits[8] = clamp(float(lg2.b.x), -20.0, 20.0);
        float spMaxL = 0.0;
        [unroll] for (int i = 1; i < 9; ++i) spMaxL = max(spMaxL, spLogits[i]);
        float spExpSum = 0.0;
        [unroll] for (int i = 0; i < 9; ++i) { spLogits[i] = exp(spLogits[i] - spMaxL); spExpSum += spLogits[i]; }
        float invSpExp = 1.0 / max(1e-6, spExpSum);

        float2 uMaj = float2(0.0, 1.0);
        float2 uMin = float2(1.0, 0.0);
        float anisoStretch = 1.0;
        if (useAniso)
        {
            float3 viewN = SafeUnit(mul((float3x3)rtViewFromWorld, n0), float3(0.0, 0.0, 1.0));
            float xyLen = length(viewN.xy);
            if (xyLen > 0.08)
            {
                uMaj = viewN.xy / xyLen;
                uMin = float2(-uMaj.y, uMaj.x);
                float flatness = saturate((minCrossCos - 0.92) / 0.07);
                anisoStretch = 1.0 + flatness * (1.0 - abs(viewN.z)) * saturate(rough * 2.2) * 1.25;
            }
        }

        float sigmaZSpec = max(1e-4, (z0 * 0.025 + 0.03) * specEdgeScale);
        float specNPow = 48.0 - 34.0 * saturate(rough);
        float roughPreMix = saturate((rough - 0.22) * 2.2);
        float w0Sp = spLogits[0] * invSpExp + 1e-4;
        float3 specSum = lerp(centerSpec, centerPreSp, roughPreMix) * w0Sp;
        float specWSum = w0Sp;

        [unroll] for (int idx = 1; idx < 9; ++idx)
        {
            int2 baseOff = SpecOffsets[idx];
            int2 off = useAniso
                ? clamp(int2(round(uMin * float(baseOff.x) + uMaj * (float(baseOff.y) * anisoStretch))), int2(-4, -4), int2(4, 4))
                : baseOff;
            uint tSlot = uint((cy + off.y) * 18 + (cx + off.x));
            float zTap = gsIndZ[tSlot];
            if (zTap <= 0.0) continue;
            float4 tSpN = float4(gsIndSpecN[tSlot]);
            float3 nTap = DecodeOctNormal(float2(tSpN.w, float(gsIndGiN[tSlot].w)));
            float dz = abs(zTap - z0) / sigmaZSpec;
            float wZ = exp(-0.5 * dz * dz);
            float cosN = saturate(dot(n0, nTap));
            float wN = pow(max(1e-5, cosN), specNPow);
            float w = (spLogits[idx] * invSpExp) * (wZ * wN);
            uint pTap = uint((py0 + off.y) * 16 + (px0 + off.x));
            float3 tapSp = lerp(tSpN.rgb, float3(gsPreSpec[pTap].rgb), roughPreMix);
            specSum += tapSp * w;
            specWSum += w;
        }
        float3 histSpFiltered = specSum / max(1e-6, specWSum);
        if (useTempGate)
        {
            float rawMixSp = saturate((Sigmoid(-float(lg3.a.y) - 1.6) - 0.05) / 0.95);
            if (rawMixSp > 0.0)
            {
                float3 rAcc = texRawA.Load(int3(halfPixel, 0)).rgb;
                float rW = 1.0;
                [unroll] for (int dy = -1; dy <= 1; ++dy)
                {
                    [unroll] for (int dx = -1; dx <= 1; ++dx)
                    {
                        if (dx == 0 && dy == 0) continue;
                        uint qSlot = uint((cy + dy) * 18 + (cx + dx));
                        float zq = gsIndZ[qSlot];
                        if (zq <= 0.0) continue;
                        float3 nq = DecodeOctNormal(float2(float(gsIndSpecN[qSlot].w), float(gsIndGiN[qSlot].w)));
                        float dz = abs(zq - z0) / sigmaZSpec;
                        float w = exp(-0.5 * dz * dz) * pow(max(1e-5, saturate(dot(n0, nq))), specNPow);
                        int2 q = clamp(halfPixel + int2(dx, dy), int2(0, 0), halfExtent - 1);
                        rAcc += texRawA.Load(int3(q, 0)).rgb * w;
                        rW += w;
                    }
                }
                histSpFiltered = lerp(histSpFiltered, rAcc / rW, rawMixSp);
            }
        }
        finalSpec = histSpFiltered * specGain;
    }

    outTexA[halfPixel] = float4(clamp(finalSpec, -32.0, 64.0), z0);
    outTexB[halfPixel] = float4(clamp(finalGi, 0.0, 64.0), z0);
}

// ============================================================================
// 阶段 1 可见性（太阳软阴影 + RTAO）：1/8 分辨率 (240x135) 16ch ConvNeXt + 14x14 共享内存 9-tap 应用
// ============================================================================

Half8 GatherVisQuarter8(int2 qCoord, int2 visExtent)
{
    int2 vBase = qCoord * 4;
    float aoSum = 0.0, shSum = 0.0, stdSum = 0.0, penMax = 0.0, lenSum = 0.0, wCnt = 0.0;
    float3 nSum = 0.0;
    [unroll] for (int oy = 0; oy < 4; ++oy)
    {
        [unroll] for (int ox = 0; ox < 4; ++ox)
        {
            int2 vp = min(vBase + int2(ox, oy), visExtent - 1);
            float4 vh = texHistA.Load(int3(vp, 0));
            if (vh.z <= 0.0) continue;
            float4 vm = texHistB.Load(int3(vp, 0));
            aoSum += vh.x;
            shSum += vh.y;
            stdSum += sqrt(max(0.0, vm.x));
            penMax = max(penMax, vm.y);
            lenSum += vh.w;
            nSum += DecodeOctNormal(vm.zw);
            wCnt += 1.0;
        }
    }
    if (wCnt < 0.5) return ZeroHalf8();
    float invC = 1.0 / wCnt;
    float3 viewN = SafeUnit(mul((float3x3)rtViewFromWorld, SafeUnit(nSum, float3(0.0, 1.0, 0.0))), float3(0.0, 0.0, 1.0));
    Half8 v;
    v.a = float16_t4(saturate(aoSum * invC), saturate(shSum * invC), saturate(stdSum * invC), saturate(penMax));
    v.b = float16_t4(viewN.x, viewN.y, viewN.z, saturate((lenSum * invC) / 24.0));
    return v;
}

[numthreads(8, 8, 1)]
void CSVisConv0(uint3 dispatchId : SV_DispatchThreadID)
{
    int ex = int(dispatchId.x);
    int ey = int(dispatchId.y);
    int eW = int(neuralDims.z);
    int eH = int(neuralDims.w);
    if (ex >= eW || ey >= eH) return;

    int2 visExtent = int2(rtVisViewport.xy);
    Half8 y0 = wData[OffVisStemB + 0u];
    Half8 y1 = wData[OffVisStemB + 1u];

    [unroll] for (uint ky = 0u; ky < 2u; ++ky)
    {
        [unroll] for (uint kx = 0u; kx < 2u; ++kx)
        {
            Half8 f = GatherVisQuarter8(int2(ex * 2 + int(kx), ey * 2 + int(ky)), visExtent);
            uint wTap = OffVisStemW + (ky * 2u + kx) * 16u;
            Accum8To16(f, wTap, y0, y1);
        }
    }

    uint outByte = (uint(ey) * uint(eW) + uint(ex)) * 32u;
    StoreHalf8Buf(outByte + 0u,  LeakyRelu8(y0));
    StoreHalf8Buf(outByte + 16u, LeakyRelu8(y1));
}

groupshared Half8 gsTile16[144][2]; // 12x12 × 16 FP16 (4.5 KiB)

[numthreads(8, 8, 1)]
void CSVisConv1(uint3 groupId : SV_GroupID, uint3 localId : SV_GroupThreadID, uint tid : SV_GroupIndex)
{
    int eW = int(neuralDims.z);
    int eH = int(neuralDims.w);
    int baseX = int(groupId.x) * 8 - 2;
    int baseY = int(groupId.y) * 8 - 2;

    for (uint idx = tid; idx < 144u; idx += 64u)
    {
        int ix = baseX + int(idx % 12u);
        int iy = baseY + int(idx / 12u);
        if (ix < 0 || ix >= eW || iy < 0 || iy >= eH)
        {
            gsTile16[idx][0] = ZeroHalf8(); gsTile16[idx][1] = ZeroHalf8();
        }
        else
        {
            uint bOff = (uint(iy) * uint(eW) + uint(ix)) * 32u;
            gsTile16[idx][0] = LoadHalf8Buf(bOff + 0u);
            gsTile16[idx][1] = LoadHalf8Buf(bOff + 16u);
        }
    }
    GroupMemoryBarrierWithGroupSync();

    int ex = int(groupId.x) * 8 + int(localId.x);
    int ey = int(groupId.y) * 8 + int(localId.y);
    if (ex >= eW || ey >= eH) return;

    Half8 d0 = wData[OffVisDw1B + 0u];
    Half8 d1 = wData[OffVisDw1B + 1u];
    [unroll] for (uint ky = 0u; ky < 3u; ++ky)
    {
        [unroll] for (uint kx = 0u; kx < 3u; ++kx)
        {
            uint sIdx = (localId.y + ky * 2u) * 12u + (localId.x + kx * 2u);
            uint wOff = OffVisDw1W + (ky * 3u + kx) * 2u;
            d0 = MadHalf8(gsTile16[sIdx][0], wData[wOff + 0u], d0);
            d1 = MadHalf8(gsTile16[sIdx][1], wData[wOff + 1u], d1);
        }
    }
    d0 = LeakyRelu8(d0); d1 = LeakyRelu8(d1);

    Half8 y0 = wData[OffVisPw1B + 0u];
    Half8 y1 = wData[OffVisPw1B + 1u];
    Accum8To16(d0, OffVisPw1W + 0u,  y0, y1);
    Accum8To16(d1, OffVisPw1W + 16u, y0, y1);

    uint cIdx = (localId.y + 2u) * 12u + (localId.x + 2u);
    uint outByte = (uint(ey) * uint(eW) + uint(ex)) * 32u;
    StoreHalf8Buf(outByte + 0u,  AddHalf8(LeakyRelu8(y0), gsTile16[cIdx][0]));
    StoreHalf8Buf(outByte + 16u, AddHalf8(LeakyRelu8(y1), gsTile16[cIdx][1]));
}

[numthreads(8, 8, 1)]
void CSVisConv2(uint3 groupId : SV_GroupID, uint3 localId : SV_GroupThreadID, uint tid : SV_GroupIndex)
{
    int eW = int(neuralDims.z);
    int eH = int(neuralDims.w);
    int baseX = int(groupId.x) * 8 - 1;
    int baseY = int(groupId.y) * 8 - 1;

    for (uint idx = tid; idx < 100u; idx += 64u)
    {
        int ix = baseX + int(idx % 10u);
        int iy = baseY + int(idx / 10u);
        if (ix < 0 || ix >= eW || iy < 0 || iy >= eH)
        {
            gsTile16[idx][0] = ZeroHalf8(); gsTile16[idx][1] = ZeroHalf8();
        }
        else
        {
            uint bOff = (uint(iy) * uint(eW) + uint(ix)) * 32u;
            gsTile16[idx][0] = LoadHalf8Buf(bOff + 0u);
            gsTile16[idx][1] = LoadHalf8Buf(bOff + 16u);
        }
    }
    GroupMemoryBarrierWithGroupSync();

    int ex = int(groupId.x) * 8 + int(localId.x);
    int ey = int(groupId.y) * 8 + int(localId.y);
    if (ex >= eW || ey >= eH) return;

    Half8 d0 = wData[OffVisDw2B + 0u];
    Half8 d1 = wData[OffVisDw2B + 1u];
    [unroll] for (uint ky = 0u; ky < 3u; ++ky)
    {
        [unroll] for (uint kx = 0u; kx < 3u; ++kx)
        {
            uint sIdx = (localId.y + ky) * 10u + (localId.x + kx);
            uint wOff = OffVisDw2W + (ky * 3u + kx) * 2u;
            d0 = MadHalf8(gsTile16[sIdx][0], wData[wOff + 0u], d0);
            d1 = MadHalf8(gsTile16[sIdx][1], wData[wOff + 1u], d1);
        }
    }
    d0 = LeakyRelu8(d0); d1 = LeakyRelu8(d1);

    Half8 y0 = wData[OffVisHeadB + 0u];
    Half8 y1 = wData[OffVisHeadB + 1u];
    Accum8To16(d0, OffVisHeadW + 0u,  y0, y1);
    Accum8To16(d1, OffVisHeadW + 16u, y0, y1);

    uint outByte = (uint(ey) * uint(eW) + uint(ex)) * 32u;
    StoreHalf8Buf(outByte + 0u,  y0);
    StoreHalf8Buf(outByte + 16u, y1);
}

static const int2 VisOffsets9[9] = {
    int2(0, 0),
    int2(-1, 0), int2(1, 0), int2(0, -1), int2(0, 1),
    int2(-3, -3), int2(3, -3), int2(-3, 3), int2(3, 3)
};

groupshared Half8      gsVisLog[16][2]; // 4x4 八分屏核参数缓存 (512 B)
groupshared float      gsVisZ[196];     // 14x14 可见性深度 (784 B)
groupshared float16_t4 gsVisData[196];  // 14x14 (ao, sh, octN.x, octN.y) (1.53 KiB)

Half8 BilerpVisLog(uint i00, uint i10, uint i01, uint i11, uint g, float16_t wx, float16_t wy)
{
    Half8 a = gsVisLog[i00][g], b = gsVisLog[i10][g], c = gsVisLog[i01][g], d = gsVisLog[i11][g];
    Half8 r;
    r.a = lerp(lerp(a.a, b.a, wx), lerp(c.a, d.a, wx), wy);
    r.b = lerp(lerp(a.b, b.b, wx), lerp(c.b, d.b, wx), wy);
    return r;
}

[numthreads(8, 8, 1)]
void CSApplyVisNeural(uint3 groupId : SV_GroupID, uint3 localId : SV_GroupThreadID,
                      uint3 dispatchId : SV_DispatchThreadID, uint tid : SV_GroupIndex)
{
    int eW = int(neuralDims.z);
    int eH = int(neuralDims.w);
    float scaleX = float(eW) * rtVisViewport.z;
    float scaleY = float(eH) * rtVisViewport.w;
    int eBaseX = int(floor((float(groupId.x * 8u) + 0.5) * scaleX - 0.5));
    int eBaseY = int(floor((float(groupId.y * 8u) + 0.5) * scaleY - 0.5));

    if (tid < 16u)
    {
        int sx = int(tid & 3u);
        int sy = int(tid >> 2u);
        uint ex = uint(clamp(eBaseX + sx, 0, eW - 1));
        uint ey = uint(clamp(eBaseY + sy, 0, eH - 1));
        uint bOff = (ey * uint(eW) + ex) * 32u;
        gsVisLog[tid][0] = LoadHalf8Buf(bOff + 0u);
        gsVisLog[tid][1] = LoadHalf8Buf(bOff + 16u);
    }

    int2 extent = int2(rtVisViewport.xy);
    int2 baseVis = int2(groupId.xy) * 8 - 3;
    for (uint idx = tid; idx < 196u; idx += 64u)
    {
        int lx = int(idx % 14u);
        int ly = int(idx / 14u);
        int2 q = clamp(baseVis + int2(lx, ly), int2(0, 0), extent - 1);
        float4 vh = texHistA.Load(int3(q, 0));
        gsVisZ[idx] = vh.z;
        if (vh.z > 0.0)
        {
            float2 octN = texHistB.Load(int3(q, 0)).zw;
            gsVisData[idx] = float16_t4(vh.x, vh.y, octN.x, octN.y);
        }
        else
        {
            gsVisData[idx] = float16_t4(vh.x, vh.y, 0.0, 0.0);
        }
    }
    GroupMemoryBarrierWithGroupSync();

    int2 pixel = int2(dispatchId.xy);
    if (any(pixel >= extent)) return;

    int cx = int(localId.x) + 3;
    int cy = int(localId.y) + 3;
    uint cSlot = uint(cy * 14 + cx);
    float z0 = gsVisZ[cSlot];
    float4 cData = float4(gsVisData[cSlot]);

    uint visScale = max(1u, rtExtraFlags.z);
    int2 fullExtent = int2(rtViewport.xy);
    if (z0 <= 0.0)
    {
        float2 outVis = saturate(cData.xy);
        [loop] for (uint sy = 0u; sy < visScale; ++sy)
            [loop] for (uint sx = 0u; sx < visScale; ++sx)
            {
                int2 dst = pixel * int(visScale) + int2(int(sx), int(sy));
                if (all(dst < fullExtent)) outVisFinal[dst] = outVis;
            }
        return;
    }

    float histLen = max(1.0, texHistA.Load(int3(pixel, 0)).w);
    float2 momXY = texHistB.Load(int3(pixel, 0)).xy;
    float variance = max(1e-5, momXY.x);
    float penumbra = saturate(momXY.y);
    float3 centerN = DecodeOctNormal(cData.zw);

    float fx = (float(pixel.x) + 0.5) * scaleX - 0.5;
    float fy = (float(pixel.y) + 0.5) * scaleY - 0.5;
    int ix = int(floor(fx));
    int iy = int(floor(fy));
    float16_t wx = float16_t(fx - floor(fx));
    float16_t wy = float16_t(fy - floor(fy));
    uint lx0 = uint(clamp(ix - eBaseX, 0, 3));
    uint lx1 = uint(clamp(ix + 1 - eBaseX, 0, 3));
    uint ly0 = uint(clamp(iy - eBaseY, 0, 3));
    uint ly1 = uint(clamp(iy + 1 - eBaseY, 0, 3));
    uint i00 = ly0 * 4u + lx0, i10 = ly0 * 4u + lx1, i01 = ly1 * 4u + lx0, i11 = ly1 * 4u + lx1;

    Half8 vg0 = BilerpVisLog(i00, i10, i01, i11, 0u, wx, wy);
    Half8 vg1 = BilerpVisLog(i00, i10, i01, i11, 1u, wx, wy);

    float aoEdgeScale = 0.4 + 3.6 * Sigmoid(float(vg1.a.x));
    float shEdgeScale = 0.25 + 3.75 * Sigmoid(float(vg1.a.y));
    float aoGain = 0.90 + 0.20 * Sigmoid(float(vg1.a.z));
    float shOuterGate = Sigmoid(float(vg1.a.w));

    float shContactLock = (histLen > 6.0 && penumbra < 0.018)
        ? saturate(penumbra / 0.018)
        : saturate((penumbra + 0.005) / 0.02);
    float shSigmaV = max(0.04, (0.35 + 2.5 * penumbra) * sqrt(variance) * shEdgeScale + 0.08 * penumbra);

    float rawL[9];
    rawL[0] = 0.0;
    rawL[1] = clamp(float(vg0.a.x), -20.0, 20.0);
    rawL[2] = clamp(float(vg0.a.y), -20.0, 20.0);
    rawL[3] = clamp(float(vg0.a.z), -20.0, 20.0);
    rawL[4] = clamp(float(vg0.a.w), -20.0, 20.0);
    rawL[5] = clamp(float(vg0.b.x), -20.0, 20.0);
    rawL[6] = clamp(float(vg0.b.y), -20.0, 20.0);
    rawL[7] = clamp(float(vg0.b.z), -20.0, 20.0);
    rawL[8] = clamp(float(vg0.b.w), -20.0, 20.0);
    float maxL = 0.0;
    [unroll] for (int i = 1; i < 9; ++i) maxL = max(maxL, rawL[i]);
    float expSum = 0.0;
    [unroll] for (int i = 0; i < 9; ++i) { rawL[i] = exp(rawL[i] - maxL); expSum += rawL[i]; }
    float invExp = 1.0 / max(1e-6, expSum);

    float sigmaZAo = max(0.02, z0 * 0.025 * aoEdgeScale);
    float sigmaZSh = max(0.015, z0 * 0.02 * shEdgeScale);
    float w0 = rawL[0] * invExp + 1e-4;
    float aoSum = cData.x * w0, aoWSum = w0;
    float shSum = cData.y * w0, shWSum = w0;

    [unroll] for (int idx = 1; idx < 9; ++idx)
    {
        int2 off = VisOffsets9[idx];
        uint tSlot = uint((cy + off.y) * 14 + (cx + off.x));
        float qZ = gsVisZ[tSlot];
        if (qZ <= 0.0) continue;
        float4 qD = float4(gsVisData[tSlot]);
        float3 qN = DecodeOctNormal(qD.zw);
        float cosN = saturate(dot(centerN, qN));
        if (cosN < 0.75) continue;
        float wN = pow(cosN, 32.0);
        float dz = abs(qZ - z0);
        float p = rawL[idx] * invExp;

        float dzAo = dz / sigmaZAo;
        float wAo = p * wN * exp(-0.5 * dzAo * dzAo);
        aoSum += qD.x * wAo;
        aoWSum += wAo;

        float dzSh = dz / sigmaZSh;
        float wVSh = exp(-abs(qD.y - cData.y) / shSigmaV);
        float outerScale = (idx > 4) ? shOuterGate : 1.0;
        float wSh = p * wN * exp(-0.5 * dzSh * dzSh) * wVSh * shContactLock * outerScale;
        shSum += qD.y * wSh;
        shWSum += wSh;
    }

    float outAo = saturate((aoSum / max(1e-6, aoWSum)) * aoGain);
    float filteredSh = saturate(shSum / max(1e-6, shWSum));
    float outShadow = rtFlags.y != 0u ? saturate(lerp(1.0, filteredSh, saturate(rtStrengths.x))) : filteredSh;
    float2 outVis = float2(outAo, outShadow);

    [loop] for (uint sy = 0u; sy < visScale; ++sy)
    {
        [loop] for (uint sx = 0u; sx < visScale; ++sx)
        {
            int2 dst = pixel * int(visScale) + int2(int(sx), int(sy));
            if (all(dst < fullExtent))
                outVisFinal[dst] = outVis;
        }
    }
}
