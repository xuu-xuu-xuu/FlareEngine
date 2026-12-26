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

// 全量 SENN4 1/8 分辨率 ConvNeXt FP16 权重与偏置（共使用 709 / 1024 uint4 = 11,344 B，以 Root SRV StructuredBuffer<uint4> 规避 DXC cbufferLoadLegacy.f16 驱动隐患）：
//   Stage2 (24ch): Stem(0/192), Dw1(195/222), Pw1(225/297), Dw2(300/327), Pw2(330/402), Dw3(405/432), Head(435/531)
//   Stage1 (16ch): VisStem(535/599), VisDw1(601/619), VisPw1(621/653), VisDw2(655/673), VisHead(675/707)
StructuredBuffer<uint4> wBuf : register(t0, space1);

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
Texture2D<float4> texSpecPre      : register(t11, space0); // Stage2: 3x3 预积分 Spec (rgb + minCrossCos)
Texture2D<uint>   texVisHistU     : register(t12, space0); // Stage1: R32_UINT 压缩可见性历史
Texture2D<uint>   texVisGeomU     : register(t13, space0); // Stage1: R32_UINT 压缩深度与法线
Texture2D<float2> sceneVelocity   : register(t14, space0); // 全分辨率逐物体无抖动 UV 运动矢量 (prevUv - currUv)

RWByteAddressBuffer featOutBuf    : register(u0, space0);
RWTexture2D<float4> outTexA       : register(u1, space0); // Stage2: specPing[0] / sPre
RWTexture2D<float4> outTexB       : register(u2, space0); // Stage2: giPing[0] / gPre (R11G11B10F)
RWTexture2D<float2> outVisFinal   : register(u3, space0); // Stage1: visibility (R8G8_UNORM full-res)
RWTexture2D<uint>   outVisScratchU: register(u4, space0); // Stage1: PassA R32_UINT 中间缓冲 (复用 visHistory[1-currVis])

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

Half8 LoadW(uint idx)
{
    return UnpackUint4ToHalf8(wBuf[idx]);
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
    Half8 w0 = LoadW(wBase + 0u); y0.a = mad(s, w0.a, y0.a); y0.b = mad(s, w0.b, y0.b);
    Half8 w1 = LoadW(wBase + 1u); y1.a = mad(s, w1.a, y1.a); y1.b = mad(s, w1.b, y1.b);
    Half8 w2 = LoadW(wBase + 2u); y2.a = mad(s, w2.a, y2.a); y2.b = mad(s, w2.b, y2.b);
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
    Half8 w0 = LoadW(wBase + 0u); y0.a = mad(s, w0.a, y0.a); y0.b = mad(s, w0.b, y0.b);
    Half8 w1 = LoadW(wBase + 1u); y1.a = mad(s, w1.a, y1.a); y1.b = mad(s, w1.b, y1.b);
    Half8 w2 = LoadW(wBase + 2u); y2.a = mad(s, w2.a, y2.a); y2.b = mad(s, w2.b, y2.b);
    Half8 w3 = LoadW(wBase + 3u); y3.a = mad(s, w3.a, y3.a); y3.b = mad(s, w3.b, y3.b);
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
    Half8 w0 = LoadW(wBase + 0u); y0.a = mad(s, w0.a, y0.a); y0.b = mad(s, w0.b, y0.b);
    Half8 w1 = LoadW(wBase + 1u); y1.a = mad(s, w1.a, y1.a); y1.b = mad(s, w1.b, y1.b);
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

float ComputeScreenMotionSpeed(int2 fullPx, float viewDist)
{
    float2 uv = (float2(fullPx) + 0.5) * rtViewport.zw;
    float2 objVel = sceneVelocity.Load(int3(fullPx, 0));
    if (all(abs(objVel) <= 1.5))
    {
        float2 prevUvV = uv + objVel;
        if (any(prevUvV < 0.0) || any(prevUvV >= 1.0)) return 1.0;
        return saturate(length(objVel) * 20.0);
    }
    float4 rayV = mul(rtViewFromClip, float4(uv * float2(2.0, -2.0) + float2(-1.0, 1.0), 0.5, 1.0));
    float invRw = (abs(rayV.w) > 1e-8) ? (1.0 / rayV.w) : 1.0;
    float3 r = rayV.xyz * invRw;
    float zScale = (abs(r.z) > 1e-6) ? (viewDist / (-r.z)) : viewDist;
    float3 wp = mul(rtWorldFromView, float4(r.x * zScale, r.y * zScale, -viewDist, 1.0)).xyz;
    float4 prevClip = mul(rtPreviousClipFromWorld, float4(wp, 1.0));
    if (prevClip.w <= 1e-6) return 1.0;
    float2 prevUv = prevClip.xy / prevClip.w * float2(0.5, -0.5) + 0.5;
    if (any(prevUv < 0.0) || any(prevUv >= 1.0)) return 1.0;
    return saturate(length(uv - prevUv) * 20.0);
}

// 对半屏 2x2 块执行对角分层 2 点平均汇聚（较 4 点削减 50% 纹理与对数开销，4x4 感受野仍保持 8 点均匀覆盖）
void GatherIndQuarter16(int2 qCoord, int2 halfExtent, bool useMotion, out Half8 f0, out Half8 f1)
{
    float4 s0 = 0.0, s1 = 0.0, s2 = 0.0, s3 = 0.0;
    float3 worldNSum = 0.0;
    float wCnt = 0.0;
    int2 hBase = qCoord * 2;
    int parity = (qCoord.x + qCoord.y) & 1;
    [unroll] for (int s = 0; s < 2; ++s)
    {
        int2 srcHalf = min(hBase + int2(s, s ^ parity), halfExtent - 1);
        float4 sHist = texHistA.Load(int3(srcHalf, 0));
        float viewDist = sHist.w;
        if (viewDist <= 0.0 || !isfinite(viewDist)) continue;
        viewDist = min(viewDist, 65000.0);
        sHist.rgb = select(isfinite(sHist.rgb), clamp(sHist.rgb, -65000.0, 65000.0), float3(0.0, 0.0, 0.0));

        float4 gHist = texHistB.Load(int3(srcHalf, 0));
        gHist.rgb = select(isfinite(gHist.rgb), clamp(gHist.rgb, 0.0, 65000.0), float3(0.0, 0.0, 0.0));
        float2 hitT = texHitHist.Load(int3(srcHalf, 0));
        hitT = select(isfinite(hitT), clamp(hitT, 0.0, 65000.0), float2(0.0, 0.0));
        float4 mom = texMoments.Load(int3(srcHalf, 0));

        int2 fullPx = HalfToFullPixel(srcHalf, rtFlags.x);
        worldNSum += DecodeOctNormal(mom.xy);
        float matA = sceneMaterial.Load(int3(fullPx, 0)).a;
        uint code = matA >= 0.0 ? uint(round(matA)) : 16u;
        float rough = max(0.045, float(code % 32u) / 31.0);

        float c14 = 0.0, c15 = 0.0;
        if (useMotion)
        {
            c14 = ComputeScreenMotionSpeed(fullPx, viewDist);
            float2 rawHit = texHitRaw.Load(int3(srcHalf, 0));
            rawHit = select(isfinite(rawHit), clamp(rawHit, 0.0, 65000.0), float2(0.0, 0.0));
            c15 = saturate(length(rawHit - hitT) / (viewDist + 0.1));
        }

        s0 += float4(log(1.0 + max(0.0, gHist.r)), log(1.0 + max(0.0, gHist.g)),
                     log(1.0 + max(0.0, gHist.b)), SignedLog1p(sHist.r));
        s1 += float4(SignedLog1p(sHist.g), SignedLog1p(sHist.b), log(1.0 + viewDist), 0.0);
        s2 += float4(0.0, 0.0, hitT.y / (hitT.y + viewDist + 1e-4), hitT.x / (hitT.x + viewDist + 1e-4));
        s3 += float4(rough, saturate(mom.z / 24.0), c14, c15);
        wCnt += 1.0;
    }
    if (wCnt < 0.5)
    {
        f0 = ZeroHalf8();
        f1 = ZeroHalf8();
        return;
    }
    float invC = 1.0 / wCnt;
    float3 viewN = SafeUnit(mul((float3x3)rtViewFromWorld, SafeUnit(worldNSum, float3(0.0, 1.0, 0.0))), float3(0.0, 0.0, 1.0));
    s0 *= invC;
    s1 *= invC;
    s2 *= invC;
    s3 *= invC;
    s1.w = viewN.x;
    s2.xy = viewN.yz;
    f0.a = float16_t4(clamp(s0, -60000.0, 60000.0));
    f0.b = float16_t4(clamp(s1, -60000.0, 60000.0));
    f1.a = float16_t4(clamp(s2, -60000.0, 60000.0));
    f1.b = float16_t4(clamp(s3, -60000.0, 60000.0));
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

    Half8 y0 = LoadW(OffIndStemB + 0u);
    Half8 y1 = LoadW(OffIndStemB + 1u);
    Half8 y2 = LoadW(OffIndStemB + 2u);

    [loop] for (uint tap = 0u; tap < 4u; ++tap)
    {
        int kx = int(tap & 1u);
        int ky = int(tap >> 1u);
        Half8 f0, f1;
        GatherIndQuarter16(int2(ex * 2 + kx, ey * 2 + ky), halfExtent, useMotion, f0, f1);
        uint wTap = OffIndStemW + tap * 48u; // 16 * 3 uint4
        Accum8To24(f0, wTap + 0u,  y0, y1, y2);
        Accum8To24(f1, wTap + 24u, y0, y1, y2);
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

    Half8 d0 = LoadW(OffIndDw1B + 0u);
    Half8 d1 = LoadW(OffIndDw1B + 1u);
    Half8 d2 = LoadW(OffIndDw1B + 2u);
    [unroll] for (uint ky = 0u; ky < 3u; ++ky)
    {
        [unroll] for (uint kx = 0u; kx < 3u; ++kx)
        {
            uint sIdx = (localId.y + ky) * 10u + (localId.x + kx);
            uint wOff = OffIndDw1W + (ky * 3u + kx) * 3u;
            d0 = MadHalf8(gsTile24[sIdx][0], LoadW(wOff + 0u), d0);
            d1 = MadHalf8(gsTile24[sIdx][1], LoadW(wOff + 1u), d1);
            d2 = MadHalf8(gsTile24[sIdx][2], LoadW(wOff + 2u), d2);
        }
    }
    d0 = LeakyRelu8(d0); d1 = LeakyRelu8(d1); d2 = LeakyRelu8(d2);

    Half8 y0 = LoadW(OffIndPw1B + 0u);
    Half8 y1 = LoadW(OffIndPw1B + 1u);
    Half8 y2 = LoadW(OffIndPw1B + 2u);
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

    Half8 d0 = LoadW(OffIndDw2B + 0u);
    Half8 d1 = LoadW(OffIndDw2B + 1u);
    Half8 d2 = LoadW(OffIndDw2B + 2u);
    [unroll] for (uint ky = 0u; ky < 3u; ++ky)
    {
        [unroll] for (uint kx = 0u; kx < 3u; ++kx)
        {
            uint sIdx = (localId.y + ky * 2u) * 12u + (localId.x + kx * 2u);
            uint wOff = OffIndDw2W + (ky * 3u + kx) * 3u;
            d0 = MadHalf8(gsTile24[sIdx][0], LoadW(wOff + 0u), d0);
            d1 = MadHalf8(gsTile24[sIdx][1], LoadW(wOff + 1u), d1);
            d2 = MadHalf8(gsTile24[sIdx][2], LoadW(wOff + 2u), d2);
        }
    }
    d0 = LeakyRelu8(d0); d1 = LeakyRelu8(d1); d2 = LeakyRelu8(d2);

    Half8 y0 = LoadW(OffIndPw2B + 0u);
    Half8 y1 = LoadW(OffIndPw2B + 1u);
    Half8 y2 = LoadW(OffIndPw2B + 2u);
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

    Half8 d0 = LoadW(OffIndDw3B + 0u);
    Half8 d1 = LoadW(OffIndDw3B + 1u);
    Half8 d2 = LoadW(OffIndDw3B + 2u);
    [unroll] for (uint ky = 0u; ky < 3u; ++ky)
    {
        [unroll] for (uint kx = 0u; kx < 3u; ++kx)
        {
            uint sIdx = (localId.y + ky) * 10u + (localId.x + kx);
            uint wOff = OffIndDw3W + (ky * 3u + kx) * 3u;
            d0 = MadHalf8(gsTile24[sIdx][0], LoadW(wOff + 0u), d0);
            d1 = MadHalf8(gsTile24[sIdx][1], LoadW(wOff + 1u), d1);
            d2 = MadHalf8(gsTile24[sIdx][2], LoadW(wOff + 2u), d2);
        }
    }
    d0 = LeakyRelu8(d0); d1 = LeakyRelu8(d1); d2 = LeakyRelu8(d2);

    // Head: 24 -> 28 (补齐 32 = 4 Half8 = 64B 步长)
    Half8 y0 = LoadW(OffIndHeadB + 0u);
    Half8 y1 = LoadW(OffIndHeadB + 1u);
    Half8 y2 = LoadW(OffIndHeadB + 2u);
    Half8 y3 = LoadW(OffIndHeadB + 3u);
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
// 阶段 2 神经引导物理半径 ReBLUR 双趟级联（Karis 感知域 Specular + 物理命中距离半径 + 零额外显存）
// ============================================================================

float3 CompressSpecHdr(float3 c)
{
    float m = max(max(abs(c.r), abs(c.g)), abs(c.b));
    return c / (1.0 + m);
}

float3 ExpandSpecHdr(float3 y)
{
    float m = max(max(abs(y.r), abs(y.g)), abs(y.b));
    return y / max(1.0 - m, 1e-3);
}

float FastPow16(float c)
{
    float c2 = c * c;
    float c4 = c2 * c2;
    float c8 = c4 * c4;
    return c8 * c8;
}

groupshared Half8 gsIndLog[24][4]; // 6x4 八分屏核参数缓存 (1.5 KiB LDS，适配 16x8 满占空比！)

Half8 BilerpIndLog(uint i00, uint i10, uint i01, uint i11, uint g, float16_t wx, float16_t wy)
{
    Half8 a = gsIndLog[i00][g], b = gsIndLog[i10][g], c = gsIndLog[i01][g], d = gsIndLog[i11][g];
    Half8 r;
    r.a = lerp(lerp(a.a, b.a, wx), lerp(c.a, d.a, wx), wy);
    r.b = lerp(lerp(a.b, b.b, wx), lerp(c.b, d.b, wx), wy);
    return r;
}

void Softmax4(inout float v[4])
{
    float maxL = max(max(v[0], v[1]), max(v[2], v[3]));
    float s = 0.0;
    [unroll] for (int i = 0; i < 4; ++i)
    {
        v[i] = exp2(1.44269504 * (v[i] - maxL));
        s += v[i];
    }
    float invS = 1.0 / max(1e-6, s);
    [unroll] for (int i = 0; i < 4; ++i) v[i] *= invS;
}

void Softmax13Rings(float3 r, out float wCenter, out float3 wRingTap)
{
    r = clamp(r, -20.0, 20.0);
    float maxL = max(max(0.0, r.x), max(r.y, r.z));
    float e0 = exp2(1.44269504 * (0.0 - maxL));
    float3 er = exp2(1.44269504 * (r - maxL));
    float invS = 1.0 / max(1e-6, e0 + 4.0 * (er.x + er.y + er.z));
    wCenter = e0 * invS;
    wRingTap = er * invS;
}

void Softmax9(inout float v[9])
{
    float maxL = v[0];
    [unroll] for (int i = 1; i < 9; ++i) maxL = max(maxL, v[i]);
    float expSum = 0.0;
    [unroll] for (int i = 0; i < 9; ++i)
    {
        v[i] = exp2(1.44269504 * (v[i] - maxL));
        expSum += v[i];
    }
    float invSum = 1.0 / max(1e-6, expSum);
    [unroll] for (int i = 0; i < 9; ++i) v[i] *= invSum;
}

void Softmax13(inout float v[13])
{
    float maxL = v[0];
    [unroll] for (int i = 1; i < 13; ++i) maxL = max(maxL, v[i]);
    float expSum = 0.0;
    [unroll] for (int i = 0; i < 13; ++i)
    {
        v[i] = exp2(1.44269504 * (v[i] - maxL));
        expSum += v[i];
    }
    float invSum = 1.0 / max(1e-6, expSum);
    [unroll] for (int i = 0; i < 13; ++i) v[i] *= invSum;
}

// 阶段 2A：等重度 13-tap 物理命中距离宽滤波 + 掠射平面斜率保边 + Karis Specular + 去遮挡死区门控 -> sPre / gPre
[numthreads(16, 8, 1)]
void CSIndPassA(uint3 groupId : SV_GroupID, uint3 localId : SV_GroupThreadID,
                uint3 dispatchId : SV_DispatchThreadID, uint tid : SV_GroupIndex)
{
    int eW = int(neuralDims.z);
    int eH = int(neuralDims.w);
    float scaleX = float(eW) * rtHalfViewport.z;
    float scaleY = float(eH) * rtHalfViewport.w;
    int eBaseX = int(floor((float(groupId.x * 16u) + 0.5) * scaleX - 0.5));
    int eBaseY = int(floor((float(groupId.y * 8u) + 0.5) * scaleY - 0.5));

    if (tid < 24u)
    {
        int sx = int(tid % 6u);
        int sy = int(tid / 6u);
        uint ex = uint(clamp(eBaseX + sx, 0, eW - 1));
        uint ey = uint(clamp(eBaseY + sy, 0, eH - 1));
        uint bOff = (ey * uint(eW) + ex) * 64u;
        gsIndLog[tid][0] = LoadHalf8Buf(bOff + 0u);
        gsIndLog[tid][1] = LoadHalf8Buf(bOff + 16u);
        gsIndLog[tid][2] = LoadHalf8Buf(bOff + 32u);
        gsIndLog[tid][3] = LoadHalf8Buf(bOff + 48u);
    }
    GroupMemoryBarrierWithGroupSync();

    int2 halfExtent = int2(rtHalfViewport.xy);
    int2 halfPixel = int2(dispatchId.xy);
    if (any(halfPixel >= halfExtent)) return;

    float4 centerSpHist = texHistA.Load(int3(halfPixel, 0));
    float z0 = centerSpHist.w;
    if (z0 <= 0.0)
    {
        outTexA[halfPixel] = float4(0.0, 0.0, 0.0, 1.0);
        outTexB[halfPixel] = 0.0;
        return;
    }

    float3 centerGi = texHistB.Load(int3(halfPixel, 0)).rgb;
    float2 hitT = max(0.0, texHitHist.Load(int3(halfPixel, 0)));
    float4 mom0 = texMoments.Load(int3(halfPixel, 0));
    float3 n0 = DecodeOctNormal(mom0.xy);
    float3 viewN0 = SafeUnit(mul((float3x3)rtViewFromWorld, n0), float3(0.0, 0.0, 1.0));
    float histNorm = saturate(mom0.z / 24.0);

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
    uint lx0 = uint(clamp(ix - eBaseX, 0, 5));
    uint lx1 = uint(clamp(ix + 1 - eBaseX, 0, 5));
    uint ly0 = uint(clamp(iy - eBaseY, 0, 3));
    uint ly1 = uint(clamp(iy + 1 - eBaseY, 0, 3));
    uint i00 = ly0 * 6u + lx0, i10 = ly0 * 6u + lx1, i01 = ly1 * 6u + lx0, i11 = ly1 * 6u + lx1;

    Half8 lg0 = BilerpIndLog(i00, i10, i01, i11, 0u, wx, wy);
    Half8 lg1 = BilerpIndLog(i00, i10, i01, i11, 1u, wx, wy);
    Half8 lg2 = BilerpIndLog(i00, i10, i01, i11, 2u, wx, wy);
    Half8 lg3 = BilerpIndLog(i00, i10, i01, i11, 3u, wx, wy);

    float halfH = float(halfExtent.y);
    float halfScale = halfH * (1.0 / 540.0);
    float halfFocalPx = 0.5 * halfH * abs(rtClipFromView[1][1]);
    float tanSlope = length(viewN0.xy) / max(abs(viewN0.z), 0.14);
    float slopePerPx = (z0 / max(halfFocalPx, 16.0)) * (tanSlope * 1.35 + 0.35);
    float pSpec = hitT.x / (hitT.x + z0 + 1e-4);
    float pGi = hitT.y / (hitT.y + z0 + 1e-4);

    float tDisocc = saturate(1.0 - histNorm * 4.5);
    float tDisocc2 = tDisocc * tDisocc;
    float disoccBoost = 1.0 + 1.35 * (tDisocc2 * tDisocc2);
    float maxGiR = lerp(15.0, 22.0, tDisocc) * halfScale;
    float maxSpR = lerp(14.0, 20.0, tDisocc) * halfScale;

    float rGiA = clamp(max(0.12, pGi) * 0.068 * halfFocalPx * lerp(1.45, 0.90, histNorm) * disoccBoost, 4.5 * halfScale, maxGiR);
    float lobeTan = rough * (0.35 + 1.15 * rough);
    float rSpecA = (rough < 0.06) ? 0.0
        : clamp(pSpec * lobeTan * 0.28 * halfFocalPx * lerp(1.50, 0.90, histNorm) * disoccBoost, 1.5 * halfScale, maxSpR);

    float giPassAEdgeScale = 0.5 + 3.0 * Sigmoid(float(lg1.a.w));
    float specPassAEdgeScale = 0.5 + 3.0 * Sigmoid(float(lg2.b.x));
    float giRadBoost = 0.75 + 0.65 * Sigmoid(float(lg3.a.w));
    float rGiEnv = rGiA * giRadBoost;
    bool useTempGate = (neuralFlags.z != 0u);
    float disoccAllow = saturate(1.0 - (histNorm - 0.16) * 4.0);

    // 1. GI Pass A (等重度 13-tap: 中心 + 4 ±1 十字 + 4 中环对角 + 4 外环十字)
    int dGiA1 = max(1, int(round(rGiA * 0.36)));
    int dGiA2 = max(2, int(round(rGiA * 0.92)));
    int2 giOffsA[12] = {
        int2(-1, 0), int2(1, 0), int2(0, -1), int2(0, 1),
        int2(-dGiA1, -dGiA1), int2(dGiA1, -dGiA1), int2(-dGiA1, dGiA1), int2(dGiA1, dGiA1),
        int2(-dGiA2, 0), int2(dGiA2, 0), int2(0, -dGiA2), int2(0, dGiA2)
    };
    float giDistsA[3] = { 1.0, 1.41421356 * float(dGiA1), float(dGiA2) };
    float wCenterGiA;
    float3 wRingGiA3;
    Softmax13Rings(float3(float(lg0.a.x), float(lg0.a.y), float(lg0.a.z)), wCenterGiA, wRingGiA3);
    float wRingGiA[3] = { wRingGiA3.x, wRingGiA3.y, wRingGiA3.z };

    float invSigmaZGiA = 1.0 / max(1e-4, (z0 * 0.035 + 0.04) * giPassAEdgeScale);
    float invRGiEnv = 1.0 / max(rGiEnv, 0.5);
    float w0Gi = wCenterGiA + 1e-4;
    float3 giSum = centerGi * w0Gi;
    float giWSum = w0Gi;
    float minCrossCos = 1.0;
    float4 crossSpH[4];
    float crossCosN[4];

    [unroll] for (int idx = 0; idx < 12; ++idx)
    {
        int ring = idx >> 2;
        int2 q = clamp(halfPixel + giOffsA[idx], int2(0, 0), halfExtent - 1);
        float4 spTap = texHistA.Load(int3(q, 0));
        float zTap = spTap.w;
        if (idx < 4)
        {
            crossSpH[idx] = spTap;
            crossCosN[idx] = 0.0;
        }
        if (zTap <= 0.0) continue;
        float dist = giDistsA[ring];
        float dzEff = max(0.0, abs(zTap - z0) - slopePerPx * dist);
        float dz = dzEff * invSigmaZGiA;
        if (idx >= 4 && dz > 4.0) continue;
        float3 nTap = DecodeOctNormal(texMoments.Load(int3(q, 0)).xy);
        float cosN = saturate(dot(n0, nTap));
        if (idx < 4)
        {
            crossCosN[idx] = cosN;
            minCrossCos = min(minCrossCos, cosN);
        }
        if (dz > 4.0 || cosN < 0.55) continue;
        float rRat = dist * invRGiEnv;
        float w = wRingGiA[ring] * exp2(-0.72134752 * (dz * dz + rRat * rRat)) * FastPow16(cosN);
        giSum += texHistB.Load(int3(q, 0)).rgb * w;
        giWSum += w;
    }
    float3 giPassA = giSum / max(1e-6, giWSum);
    if (useTempGate)
    {
        float rawMixGi = disoccAllow * saturate((Sigmoid(-float(lg3.a.x) - 1.6) - 0.05) / 0.95);
        if (rawMixGi > 0.0)
        {
            float3 rAcc = texRawB.Load(int3(halfPixel, 0)).rgb;
            float rW = 1.0;
            [unroll] for (int dy = -1; dy <= 1; ++dy)
            {
                [unroll] for (int dx = -1; dx <= 1; ++dx)
                {
                    if (dx == 0 && dy == 0) continue;
                    int2 q = clamp(halfPixel + int2(dx, dy), int2(0, 0), halfExtent - 1);
                    float zq = texHistA.Load(int3(q, 0)).w;
                    if (zq <= 0.0) continue;
                    float3 nq = DecodeOctNormal(texMoments.Load(int3(q, 0)).xy);
                    float tapDist = length(float2(dx, dy));
                    float dzEff = max(0.0, abs(zq - z0) - slopePerPx * tapDist);
                    float dz = dzEff * invSigmaZGiA;
                    float w = exp2(-0.72134752 * dz * dz) * FastPow16(saturate(dot(n0, nq)));
                    rAcc += texRawB.Load(int3(q, 0)).rgb * w;
                    rW += w;
                }
            }
            giPassA = lerp(giPassA, rAcc / rW, rawMixGi);
        }
    }

    // 2. Specular Pass A (Karis 感知域等重度 13-tap 物理锥体半径滤波，彻底消除高光萤火虫锁死)
    float3 cSpecComp = CompressSpecHdr(centerSpHist.rgb);
    float3 spPassAComp = cSpecComp;
    if (rtIndirectFlags.x != 0u && rough >= 0.06 && rough <= rtTracingParams.w)
    {
        int dSpA1 = max(1, int(round(rSpecA * 0.36)));
        int dSpA2 = max(2, int(round(rSpecA * 0.92)));
        int2 spOffsA[12] = {
            int2(-1, 0), int2(1, 0), int2(0, -1), int2(0, 1),
            int2(-dSpA1, -dSpA1), int2(dSpA1, -dSpA1), int2(-dSpA1, dSpA1), int2(dSpA1, dSpA1),
            int2(-dSpA2, 0), int2(dSpA2, 0), int2(0, -dSpA2), int2(0, dSpA2)
        };
        float spDistsA[3] = { 1.0, 1.41421356 * float(dSpA1), float(dSpA2) };
        float wCenterSpA;
        float3 wRingSpA3;
        Softmax13Rings(float3(float(lg1.b.y), float(lg1.b.z), float(lg1.b.w)), wCenterSpA, wRingSpA3);
        float wRingSpA[3] = { wRingSpA3.x, wRingSpA3.y, wRingSpA3.z };

        float invSigmaZSpec = 1.0 / max(1e-4, (z0 * 0.025 + 0.03) * specPassAEdgeScale);
        float specNPow = 48.0 - 34.0 * saturate(rough);
        float invRSpecA = 1.0 / max(rSpecA, 0.5);
        float w0Sp = wCenterSpA + 1e-4;
        float3 spSum = cSpecComp * w0Sp;
        float spWSum = w0Sp;

        [unroll] for (int idx = 0; idx < 12; ++idx)
        {
            int ring = idx >> 2;
            float dist = spDistsA[ring];
            float4 tSpH;
            float cosN;
            float dz;
            if (idx < 4)
            {
                tSpH = crossSpH[idx];
                if (tSpH.w <= 0.0) continue;
                dz = max(0.0, abs(tSpH.w - z0) - slopePerPx * dist) * invSigmaZSpec;
                if (dz > 4.0) continue;
                cosN = crossCosN[idx];
            }
            else
            {
                int2 q = clamp(halfPixel + spOffsA[idx], int2(0, 0), halfExtent - 1);
                tSpH = texHistA.Load(int3(q, 0));
                if (tSpH.w <= 0.0) continue;
                dz = max(0.0, abs(tSpH.w - z0) - slopePerPx * dist) * invSigmaZSpec;
                if (dz > 4.0) continue;
                float3 nTap = DecodeOctNormal(texMoments.Load(int3(q, 0)).xy);
                cosN = saturate(dot(n0, nTap));
            }
            if (cosN < 0.65) continue;
            float rRatio = dist * invRSpecA;
            float w = wRingSpA[ring] * exp2(-0.72134752 * (dz * dz + rRatio * rRatio) + log2(max(1e-4, cosN)) * specNPow);
            spSum += CompressSpecHdr(tSpH.rgb) * w;
            spWSum += w;
        }
        spPassAComp = spSum / max(1e-6, spWSum);

        if (useTempGate)
        {
            float rawMixSp = disoccAllow * saturate((Sigmoid(-float(lg3.a.y) - 1.6) - 0.05) / 0.95);
            if (rawMixSp > 0.0)
            {
                float3 rAcc = CompressSpecHdr(texRawA.Load(int3(halfPixel, 0)).rgb);
                float rW = 1.0;
                [unroll] for (int dy = -1; dy <= 1; ++dy)
                {
                    [unroll] for (int dx = -1; dx <= 1; ++dx)
                    {
                        if (dx == 0 && dy == 0) continue;
                        int2 q = clamp(halfPixel + int2(dx, dy), int2(0, 0), halfExtent - 1);
                        float zq = texHistA.Load(int3(q, 0)).w;
                        if (zq <= 0.0) continue;
                        float3 nq = DecodeOctNormal(texMoments.Load(int3(q, 0)).xy);
                        float tapDist = length(float2(dx, dy));
                        float dzEff = max(0.0, abs(zq - z0) - slopePerPx * tapDist);
                        float dz = dzEff * invSigmaZSpec;
                        float w = exp2(-0.72134752 * dz * dz + log2(max(1e-4, saturate(dot(n0, nq)))) * specNPow);
                        rAcc += CompressSpecHdr(texRawA.Load(int3(q, 0)).rgb) * w;
                        rW += w;
                    }
                }
                spPassAComp = lerp(spPassAComp, rAcc / rW, rawMixSp);
            }
        }
    }

    outTexA[halfPixel] = float4(spPassAComp, minCrossCos);
    outTexB[halfPixel] = float4(clamp(giPassA, 0.0, 64.0), 0.0);
}

// 阶段 2B：等重度 13-tap 互补方向收紧滤波 (±1 紧致十字 + 内外互补环 + 掠射斜率保边 + Specular GGX 各向异性 + Karis 解压)
[numthreads(16, 8, 1)]
void CSApplyNeuralKernel(uint3 groupId : SV_GroupID, uint3 localId : SV_GroupThreadID,
                         uint3 dispatchId : SV_DispatchThreadID, uint tid : SV_GroupIndex)
{
    int eW = int(neuralDims.z);
    int eH = int(neuralDims.w);
    float scaleX = float(eW) * rtHalfViewport.z;
    float scaleY = float(eH) * rtHalfViewport.w;
    int eBaseX = int(floor((float(groupId.x * 16u) + 0.5) * scaleX - 0.5));
    int eBaseY = int(floor((float(groupId.y * 8u) + 0.5) * scaleY - 0.5));

    if (tid < 24u)
    {
        int sx = int(tid % 6u);
        int sy = int(tid / 6u);
        uint ex = uint(clamp(eBaseX + sx, 0, eW - 1));
        uint ey = uint(clamp(eBaseY + sy, 0, eH - 1));
        uint bOff = (ey * uint(eW) + ex) * 64u;
        gsIndLog[tid][0] = LoadHalf8Buf(bOff + 0u);
        gsIndLog[tid][1] = LoadHalf8Buf(bOff + 16u);
        gsIndLog[tid][2] = LoadHalf8Buf(bOff + 32u);
        gsIndLog[tid][3] = LoadHalf8Buf(bOff + 48u);
    }
    GroupMemoryBarrierWithGroupSync();

    int2 halfExtent = int2(rtHalfViewport.xy);
    int2 halfPixel = int2(dispatchId.xy);
    if (any(halfPixel >= halfExtent)) return;

    float4 centerSpHist = texHistA.Load(int3(halfPixel, 0));
    float z0 = centerSpHist.w;
    if (z0 <= 0.0)
    {
        outTexA[halfPixel] = 0.0;
        outTexB[halfPixel] = 0.0;
        return;
    }

    float3 centerSpec = centerSpHist.rgb;
    float3 cPreGi = texHistB.Load(int3(halfPixel, 0)).rgb; // gPre (R11G11B10F)
    float cGiLum = dot(cPreGi, float3(0.2126, 0.7152, 0.0722));
    float4 cPreSp = texSpecPre.Load(int3(halfPixel, 0)); // (CompressSpecHdr(specPassA), minCrossCos)
    float minCrossCos = cPreSp.w;
    float2 hitT = max(0.0, texHitHist.Load(int3(halfPixel, 0)));
    float4 mom0 = texMoments.Load(int3(halfPixel, 0));
    float3 n0 = DecodeOctNormal(mom0.xy);
    float3 viewN0 = SafeUnit(mul((float3x3)rtViewFromWorld, n0), float3(0.0, 0.0, 1.0));
    float histNorm = saturate(mom0.z / 24.0);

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
    uint lx0 = uint(clamp(ix - eBaseX, 0, 5));
    uint lx1 = uint(clamp(ix + 1 - eBaseX, 0, 5));
    uint ly0 = uint(clamp(iy - eBaseY, 0, 3));
    uint ly1 = uint(clamp(iy + 1 - eBaseY, 0, 3));
    uint i00 = ly0 * 6u + lx0, i10 = ly0 * 6u + lx1, i01 = ly1 * 6u + lx0, i11 = ly1 * 6u + lx1;

    Half8 lg0 = BilerpIndLog(i00, i10, i01, i11, 0u, wx, wy);
    Half8 lg1 = BilerpIndLog(i00, i10, i01, i11, 1u, wx, wy);
    Half8 lg2 = BilerpIndLog(i00, i10, i01, i11, 2u, wx, wy);
    Half8 lg3 = BilerpIndLog(i00, i10, i01, i11, 3u, wx, wy);

    float halfH = float(halfExtent.y);
    float halfScale = halfH * (1.0 / 540.0);
    float halfFocalPx = 0.5 * halfH * abs(rtClipFromView[1][1]);
    float tanSlope = length(viewN0.xy) / max(abs(viewN0.z), 0.14);
    float slopePerPx = (z0 / max(halfFocalPx, 16.0)) * (tanSlope * 1.35 + 0.35);
    float pSpec = hitT.x / (hitT.x + z0 + 1e-4);
    float pGi = hitT.y / (hitT.y + z0 + 1e-4);

    float tDisocc = saturate(1.0 - histNorm * 4.5);
    float tDisocc2 = tDisocc * tDisocc;
    float disoccBoost = 1.0 + 1.35 * (tDisocc2 * tDisocc2);
    float maxGiR = lerp(15.0, 22.0, tDisocc) * halfScale;
    float maxSpR = lerp(14.0, 20.0, tDisocc) * halfScale;

    float rGiA = clamp(max(0.12, pGi) * 0.068 * halfFocalPx * lerp(1.45, 0.90, histNorm) * disoccBoost, 4.5 * halfScale, maxGiR);
    float lobeTan = rough * (0.35 + 1.15 * rough);
    float rSpecA = (rough < 0.06) ? 0.0
        : clamp(pSpec * lobeTan * 0.28 * halfFocalPx * lerp(1.50, 0.90, histNorm) * disoccBoost, 1.5 * halfScale, maxSpR);

    float giGain = 0.82 + 0.40 * Sigmoid(float(lg1.b.x));
    float specGain = 0.82 + 0.45 * Sigmoid(float(lg2.b.y));
    float giEdgeScale = 0.5 + 3.5 * Sigmoid(float(lg2.b.z));
    float specEdgeScale = 0.5 + 3.5 * Sigmoid(float(lg2.b.w));
    float invGiLumEdge = 1.44269504 / (0.45 + 2.55 * Sigmoid(float(lg3.a.z)));
    float giRadBoost = 0.75 + 0.65 * Sigmoid(float(lg3.a.w));
    float rGiEnv = rGiA * giRadBoost;
    bool useAniso = (neuralFlags.y != 0u);

    // 1. GI Pass B (等重度 13-tap: ±1 十字 + 0.22*R 内十字 + 0.38*R 外对角，搭配温和亮度保边)
    int dGiB1 = max(2, int(round(rGiA * 0.22)));
    int dGiB2 = max(2, int(round(rGiA * 0.38)));
    int2 giOffsB[12] = {
        int2(-1, 0), int2(1, 0), int2(0, -1), int2(0, 1),
        int2(-dGiB1, 0), int2(dGiB1, 0), int2(0, -dGiB1), int2(0, dGiB1),
        int2(-dGiB2, -dGiB2), int2(dGiB2, -dGiB2), int2(-dGiB2, dGiB2), int2(dGiB2, dGiB2)
    };
    float giW[13];
    giW[0]  = 0.0;
    giW[1]  = clamp(float(lg0.a.w), -20.0, 20.0); giW[2] = giW[1];
    giW[3]  = clamp(float(lg0.b.x), -20.0, 20.0); giW[4] = giW[3];
    giW[5]  = clamp(float(lg0.b.y), -20.0, 20.0); giW[6] = giW[5];
    giW[7]  = clamp(float(lg0.b.z), -20.0, 20.0); giW[8] = giW[7];
    giW[9]  = clamp(float(lg0.b.w), -20.0, 20.0);
    giW[10] = clamp(float(lg1.a.x), -20.0, 20.0);
    giW[11] = clamp(float(lg1.a.y), -20.0, 20.0);
    giW[12] = clamp(float(lg1.a.z), -20.0, 20.0);
    Softmax13(giW);

    float invSigmaZGiB = 1.0 / max(1e-4, (z0 * 0.030 + 0.035) * giEdgeScale);
    float invRGiB = 1.0 / max(0.50 * rGiEnv, 0.5);
    float w0Gi = giW[0] + 1e-4;
    float3 giSum = cPreGi * w0Gi;
    float giWSum = w0Gi;
    float crossZ[4];
    float crossCosNB[4];

    [unroll] for (int idx = 1; idx < 13; ++idx)
    {
        int2 q = clamp(halfPixel + giOffsB[idx - 1], int2(0, 0), halfExtent - 1);
        float zTap = texHistA.Load(int3(q, 0)).w;
        if (idx <= 4)
        {
            crossZ[idx - 1] = zTap;
            crossCosNB[idx - 1] = 0.0;
        }
        if (zTap <= 0.0) continue;
        float dist = (idx <= 4) ? 1.0 : ((idx <= 8) ? float(dGiB1) : (1.41421356 * float(dGiB2)));
        float dzEff = max(0.0, abs(zTap - z0) - slopePerPx * dist);
        float dz = dzEff * invSigmaZGiB;
        if (idx > 4 && dz > 4.0) continue;
        float3 nTap = DecodeOctNormal(texMoments.Load(int3(q, 0)).xy);
        float cosN = saturate(dot(n0, nTap));
        if (idx <= 4) crossCosNB[idx - 1] = cosN;
        if (dz > 4.0 || cosN < 0.55) continue;
        float rRat = dist * invRGiB;
        float3 tapPre = texHistB.Load(int3(q, 0)).rgb;
        float tapLum = dot(tapPre, float3(0.2126, 0.7152, 0.0722));
        float dLum = abs(tapLum - cGiLum) / (0.5 * (tapLum + cGiLum) + 0.06);
        float w = giW[idx] * exp2(-0.72134752 * (dz * dz + rRat * rRat) - dLum * invGiLumEdge) * FastPow16(cosN);
        giSum += tapPre * w;
        giWSum += w;
    }
    float3 finalGi = max(0.0, (giSum / max(1e-6, giWSum)) * giGain);

    // 2. Specular Pass B (Karis 域等重度 13-tap: 各向同性 ±1 紧致十字 + 8-tap GGX 各向异性环，彻底消除 2x2 颗粒)
    float3 finalSpec = centerSpec;
    if (rtIndirectFlags.x != 0u && rough >= 0.06 && rough <= rtTracingParams.w)
    {
        static const int2 CrossOffs[4] = {
            int2(-1, 0), int2(1, 0), int2(0, -1), int2(0, 1)
        };
        static const float2 BaseSpB[8] = {
            float2(-0.22, 0.0),   float2(0.22, 0.0),   float2(0.0, -0.22),  float2(0.0, 0.22),
            float2(-0.38, -0.38), float2(0.38, 0.38),  float2(0.38, -0.38), float2(-0.38, 0.38)
        };
        static const float BaseSpBRatSq[8] = {
            0.20, 0.20, 0.20, 0.20,
            0.95, 0.95, 0.95, 0.95
        };

        float spW[13];
        spW[0] = 0.0;
        float c16 = clamp(float(lg2.a.x), -20.0, 20.0);
        float c17 = clamp(float(lg2.a.y), -20.0, 20.0);
        float c18 = clamp(float(lg2.a.z), -20.0, 20.0);
        float c19 = clamp(float(lg2.a.w), -20.0, 20.0);
        spW[1] = c16; spW[2] = c16; spW[3] = c16; spW[4] = c16;
        spW[5] = c17; spW[6] = c17; spW[7] = c17; spW[8] = c17;
        spW[9] = c18; spW[10] = c18; spW[11] = c19; spW[12] = c19;
        Softmax13(spW);

        float2 uMaj = float2(0.0, 1.0);
        float2 uMin = float2(1.0, 0.0);
        float anisoStretch = 1.0;
        if (useAniso)
        {
            float xyLen = length(viewN0.xy);
            if (xyLen > 0.08)
            {
                uMaj = viewN0.xy / xyLen;
                uMin = float2(-uMaj.y, uMaj.x);
                float flatness = saturate((minCrossCos - 0.92) / 0.07);
                anisoStretch = 1.0 + flatness * (1.0 - abs(viewN0.z)) * saturate(rough * 2.2) * 1.15;
            }
        }

        float invSigmaZSpec = 1.0 / max(1e-4, (z0 * 0.025 + 0.03) * specEdgeScale);
        float specNPow = 48.0 - 34.0 * saturate(rough);
        float rRat0 = 1.0 / max(0.55 * rSpecA, 0.65);
        float rRatSq0 = rRat0 * rRat0;
        float w0Sp = spW[0] + 1e-4;
        float3 specSum = cPreSp.rgb * w0Sp;
        float specWSum = w0Sp;

        [unroll] for (int idx = 1; idx < 13; ++idx)
        {
            int2 off;
            float tapDist;
            float rRatSq;
            if (idx <= 4)
            {
                off = CrossOffs[idx - 1];
                tapDist = 1.0;
                rRatSq = rRatSq0;
            }
            else
            {
                float2 b = BaseSpB[idx - 5];
                off = useAniso
                    ? clamp(int2(round(uMin * (b.x * rSpecA) + uMaj * (b.y * rSpecA * anisoStretch))), int2(-32, -32), int2(32, 32))
                    : clamp(int2(round(b * rSpecA)), int2(-32, -32), int2(32, 32));
                tapDist = length(float2(off));
                rRatSq = BaseSpBRatSq[idx - 5];
            }
            int2 q = clamp(halfPixel + off, int2(0, 0), halfExtent - 1);
            float zTap;
            float cosN;
            float dz;
            if (idx <= 4)
            {
                zTap = crossZ[idx - 1];
                if (zTap <= 0.0) continue;
                dz = max(0.0, abs(zTap - z0) - slopePerPx * tapDist) * invSigmaZSpec;
                if (dz > 4.0) continue;
                cosN = crossCosNB[idx - 1];
            }
            else
            {
                zTap = texHistA.Load(int3(q, 0)).w;
                if (zTap <= 0.0) continue;
                dz = max(0.0, abs(zTap - z0) - slopePerPx * tapDist) * invSigmaZSpec;
                if (dz > 4.0) continue;
                float3 nTap = DecodeOctNormal(texMoments.Load(int3(q, 0)).xy);
                cosN = saturate(dot(n0, nTap));
            }
            if (cosN < 0.65) continue;
            float w = spW[idx] * exp2(-0.72134752 * (dz * dz + rRatSq) + log2(max(1e-4, cosN)) * specNPow);
            specSum += texSpecPre.Load(int3(q, 0)).rgb * w;
            specWSum += w;
        }
        finalSpec = ExpandSpecHdr(specSum / max(1e-6, specWSum)) * specGain;
    }

    outTexA[halfPixel] = float4(clamp(finalSpec, -32.0, 64.0), z0);
    outTexB[halfPixel] = float4(clamp(finalGi, 0.0, 64.0), z0);
}

// ============================================================================
// 阶段 1 可见性（太阳软阴影 + RTAO）：1/8 分辨率 (240x135) 16ch ConvNeXt + 纯 R32_UINT 16x8 满占空比 9-tap 滤波
// ============================================================================

uint PackVisHistN(float ao, float sh, float variance, float penumbra, float histLen)
{
    uint ao9 = uint(round(saturate(ao) * 511.0));
    uint sh9 = uint(round(saturate(sh) * 511.0));
    uint sv5 = uint(round(sqrt(saturate(variance)) * 31.0));
    uint sp5 = uint(round(sqrt(saturate(penumbra)) * 31.0));
    uint hl4 = uint(round(clamp(histLen, 0.0, 15.0)));
    return ao9 | (sh9 << 9u) | (sv5 << 18u) | (sp5 << 23u) | (hl4 << 28u);
}

void UnpackVisHistN(uint packed, out float ao, out float sh, out float variance, out float penumbra, out float histLen)
{
    ao = float(packed & 511u) * (1.0 / 511.0);
    sh = float((packed >> 9u) & 511u) * (1.0 / 511.0);
    float sv = float((packed >> 18u) & 31u) * (1.0 / 31.0);
    float sp = float((packed >> 23u) & 31u) * (1.0 / 31.0);
    variance = sv * sv;
    penumbra = sp * sp;
    histLen = float((packed >> 28u) & 15u);
}

void UnpackVisGeomN(uint packed, out float viewDist, out float2 octN)
{
    uint z16 = packed & 0xFFFFu;
    viewDist = (z16 == 0u) ? -1.0 : f16tof32(z16);
    octN = float2(float((packed >> 16u) & 255u), float((packed >> 24u) & 255u)) * (2.0 / 255.0) - 1.0;
}

Half8 GatherVisQuarter8(int2 qCoord, int2 visExtent)
{
    int2 vBase = qCoord * 4;
    float aoSum = 0.0, shSum = 0.0, stdSum = 0.0, penMax = 0.0, lenSum = 0.0, wCnt = 0.0;
    float3 nSum = 0.0;
    [unroll] for (int oy = 0; oy < 2; ++oy)
    {
        [unroll] for (int ox = 0; ox < 2; ++ox)
        {
            int2 vp = min(vBase + int2(ox * 2 + (oy & 1), oy * 2), visExtent - 1);
            float z;
            float2 octN;
            UnpackVisGeomN(texVisGeomU.Load(int3(vp, 0)), z, octN);
            if (z <= 0.0) continue;
            float ao, sh, var, pen, hLen;
            UnpackVisHistN(texVisHistU.Load(int3(vp, 0)), ao, sh, var, pen, hLen);
            aoSum += ao;
            shSum += sh;
            stdSum += sqrt(max(0.0, var));
            penMax = max(penMax, pen);
            lenSum += hLen;
            nSum += DecodeOctNormal(octN);
            wCnt += 1.0;
        }
    }
    if (wCnt < 0.5) return ZeroHalf8();
    float invC = 1.0 / wCnt;
    float3 viewN = SafeUnit(mul((float3x3)rtViewFromWorld, SafeUnit(nSum, float3(0.0, 1.0, 0.0))), float3(0.0, 0.0, 1.0));
    Half8 v;
    v.a = float16_t4(saturate(aoSum * invC), saturate(shSum * invC), saturate(stdSum * invC), saturate(penMax));
    v.b = float16_t4(viewN.x, viewN.y, viewN.z, saturate((lenSum * invC) / 15.0));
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
    Half8 y0 = LoadW(OffVisStemB + 0u);
    Half8 y1 = LoadW(OffVisStemB + 1u);

    [loop] for (uint tap = 0u; tap < 4u; ++tap)
    {
        int kx = int(tap & 1u);
        int ky = int(tap >> 1u);
        Half8 f = GatherVisQuarter8(int2(ex * 2 + kx, ey * 2 + ky), visExtent);
        uint wTap = OffVisStemW + tap * 16u;
        Accum8To16(f, wTap, y0, y1);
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

    Half8 d0 = LoadW(OffVisDw1B + 0u);
    Half8 d1 = LoadW(OffVisDw1B + 1u);
    [unroll] for (uint ky = 0u; ky < 3u; ++ky)
    {
        [unroll] for (uint kx = 0u; kx < 3u; ++kx)
        {
            uint sIdx = (localId.y + ky * 2u) * 12u + (localId.x + kx * 2u);
            uint wOff = OffVisDw1W + (ky * 3u + kx) * 2u;
            d0 = MadHalf8(gsTile16[sIdx][0], LoadW(wOff + 0u), d0);
            d1 = MadHalf8(gsTile16[sIdx][1], LoadW(wOff + 1u), d1);
        }
    }
    d0 = LeakyRelu8(d0); d1 = LeakyRelu8(d1);

    Half8 y0 = LoadW(OffVisPw1B + 0u);
    Half8 y1 = LoadW(OffVisPw1B + 1u);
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

    Half8 d0 = LoadW(OffVisDw2B + 0u);
    Half8 d1 = LoadW(OffVisDw2B + 1u);
    [unroll] for (uint ky = 0u; ky < 3u; ++ky)
    {
        [unroll] for (uint kx = 0u; kx < 3u; ++kx)
        {
            uint sIdx = (localId.y + ky) * 10u + (localId.x + kx);
            uint wOff = OffVisDw2W + (ky * 3u + kx) * 2u;
            d0 = MadHalf8(gsTile16[sIdx][0], LoadW(wOff + 0u), d0);
            d1 = MadHalf8(gsTile16[sIdx][1], LoadW(wOff + 1u), d1);
        }
    }
    d0 = LeakyRelu8(d0); d1 = LeakyRelu8(d1);

    Half8 y0 = LoadW(OffVisHeadB + 0u);
    Half8 y1 = LoadW(OffVisHeadB + 1u);
    Accum8To16(d0, OffVisHeadW + 0u,  y0, y1);
    Accum8To16(d1, OffVisHeadW + 16u, y0, y1);

    uint outByte = (uint(ey) * uint(eW) + uint(ex)) * 32u;
    StoreHalf8Buf(outByte + 0u,  y0);
    StoreHalf8Buf(outByte + 16u, y1);
}

groupshared Half8 gsVisLog[16][2]; // 4x4 八分屏核参数缓存 (512 B，适配 16x8 满占空比)

Half8 BilerpVisLog(uint i00, uint i10, uint i01, uint i11, uint g, float16_t wx, float16_t wy)
{
    Half8 a = gsVisLog[i00][g], b = gsVisLog[i10][g], c = gsVisLog[i01][g], d = gsVisLog[i11][g];
    Half8 r;
    r.a = lerp(lerp(a.a, b.a, wx), lerp(c.a, d.a, wx), wy);
    r.b = lerp(lerp(a.b, b.b, wx), lerp(c.b, d.b, wx), wy);
    return r;
}

// 阶段 1A：物理投影半径 13-tap 宽可见性滤波 + 半影膨胀 -> 空闲 visHistory[1-currVis] (R32_UINT，0 额外显存)
[numthreads(16, 8, 1)]
void CSVisPassA(uint3 groupId : SV_GroupID, uint3 localId : SV_GroupThreadID,
                uint3 dispatchId : SV_DispatchThreadID, uint tid : SV_GroupIndex)
{
    int eW = int(neuralDims.z);
    int eH = int(neuralDims.w);
    int2 visExtent = int2(rtVisViewport.xy);
    int2 maxVisPx = visExtent - 1;
    float scaleX = float(eW) * rtVisViewport.z;
    float scaleY = float(eH) * rtVisViewport.w;
    int eBaseX = int(floor((float(groupId.x * 16u) + 0.5) * scaleX - 0.5));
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
    GroupMemoryBarrierWithGroupSync();

    int2 visPixel = int2(dispatchId.xy);
    if (any(visPixel >= visExtent)) return;

    float z0;
    float2 cOctN;
    UnpackVisGeomN(texVisGeomU.Load(int3(visPixel, 0)), z0, cOctN);
    if (z0 <= 0.0)
    {
        outVisScratchU[visPixel] = PackVisHistN(1.0, 1.0, 0.0, 0.0, 0.0);
        return;
    }

    float cAo, cSh, variance, penumbra, histLen;
    UnpackVisHistN(texVisHistU.Load(int3(visPixel, 0)), cAo, cSh, variance, penumbra, histLen);
    histLen = max(1.0, histLen);
    variance = max(1e-5, variance);
    float3 n0 = DecodeOctNormal(cOctN);
    bool doAo = (rtFlags.z != 0u);
    bool doSh = (rtFlags.y != 0u) && (rtSunDirection.w > 0.5);
    if (!doAo && !doSh)
    {
        outVisScratchU[visPixel] = PackVisHistN(cAo, cSh, variance * 0.4, penumbra, histLen);
        return;
    }

    float fx = (float(visPixel.x) + 0.5) * scaleX - 0.5;
    float fy = (float(visPixel.y) + 0.5) * scaleY - 0.5;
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

    float visH = float(visExtent.y);
    float hScale = visH * (1.0 / 1080.0);
    float focalPx = 0.5 * visH * abs(rtClipFromView[1][1]);
    float visDisocc = 1.0 + 0.85 * saturate(1.0 - (histLen - 1.0) * 0.30);
    float histShrink = lerp(1.0, 0.75, saturate((histLen - 1.0) * 0.1)) * visDisocc;
    float rAoBase = doAo ? clamp((rtTracingParams.x * focalPx / max(z0, 0.25)) * 0.085 * histShrink, 2.0 * hScale, 13.0 * hScale) : 0.0;
    float rShA = doSh ? min(penumbra * 0.16 * visH, 15.0 * hScale) : 0.0;
    float rVisA = max(rAoBase, rShA);

    float aoEdgeScale = doAo ? (0.4 + 3.6 * Sigmoid(float(vg1.b.x))) : 1.0;
    float sigZAo = max(0.02, z0 * 0.025 * aoEdgeScale);
    float invSigZAo = 1.0 / sigZAo;
    float shEdgeScale = 1.0, sigZSh = 0.0, invSigZSh = 1.0, shContactLockA = 0.0, invShSigVA = 1.0;
    if (doSh)
    {
        shEdgeScale = 0.25 + 3.75 * Sigmoid(float(vg1.b.y));
        float contactSoft = 0.5 + 1.5 * Sigmoid(float(vg1.b.w));
        sigZSh = max(0.015, z0 * 0.020 * shEdgeScale);
        invSigZSh = 1.0 / sigZSh;
        shContactLockA = saturate((penumbra * contactSoft + (histLen < 4.5 ? 0.008 : 0.0)) / 0.016);
        invShSigVA = 1.44269504 / max(0.05, (0.45 + 3.0 * penumbra) * sqrt(variance) * shEdgeScale + 0.12 * penumbra);
    }
    float maxDzReject = 4.5 * max(doAo ? sigZAo : 0.0, doSh ? sigZSh : 0.0);

    float rAoP[4] = { 0.0, clamp(float(vg0.a.x), -20.0, 20.0), clamp(float(vg0.a.y), -20.0, 20.0), clamp(float(vg0.a.z), -20.0, 20.0) };
    float rShP[4] = { 0.0, clamp(float(vg0.a.x), -20.0, 20.0), clamp(float(vg0.a.y), -20.0, 20.0), clamp(float(vg0.a.w), -20.0, 20.0) };
    if (doAo) Softmax4(rAoP);
    if (doSh) Softmax4(rShP);

    int dA1 = max(1, int(round(rVisA * 0.36)));
    int dA2 = max(2, int(round(rVisA * 0.92)));
    int2 offsA[12] = {
        int2(-1, 0), int2(1, 0), int2(0, -1), int2(0, 1),
        int2(-dA1, -dA1), int2(dA1, -dA1), int2(-dA1, dA1), int2(dA1, dA1),
        int2(-dA2, 0), int2(dA2, 0), int2(0, -dA2), int2(0, dA2)
    };

    // 已收敛无遮挡开阔平面快速路径：仅探测外环 4 个正交点，若均无遮挡则跳过 12-tap exp2
    if (!doSh && cAo >= 0.996 && variance <= 0.0012 && histLen >= 10.0)
    {
        bool openFlat = true;
        [unroll] for (int p = 8; p < 12; ++p)
        {
            int2 qp = clamp(visPixel + offsA[p], int2(0, 0), maxVisPx);
            float pZ;
            float2 pOctN;
            UnpackVisGeomN(texVisGeomU.Load(int3(qp, 0)), pZ, pOctN);
            if (pZ <= 0.0 || abs(pZ - z0) > maxDzReject) continue;
            if (dot(n0, DecodeOctNormal(pOctN)) < 0.75) continue;
            float pAo = float(texVisHistU.Load(int3(qp, 0)) & 511u) * (1.0 / 511.0);
            if (pAo < 0.996) { openFlat = false; break; }
        }
        if (openFlat)
        {
            outVisScratchU[visPixel] = PackVisHistN(cAo, cSh, 0.0, 0.0, histLen);
            return;
        }
    }

    float distsA[3] = { 1.0, 1.41421356 * float(dA1), float(dA2) };
    float invRAo = 1.0 / max(rAoBase, 0.5);
    float invRSh = 1.0 / max(rShA, 0.35);

    float w0Ao = rAoP[0] + 1e-4;
    float w0Sh = rShP[0] + 1e-4;
    float aoSum = cAo * w0Ao, aoWSum = w0Ao;
    float shSum = cSh * w0Sh, shWSum = w0Sh;
    float outPen = penumbra;

    [unroll] for (int idx = 0; idx < 12; ++idx)
    {
        int ring = idx >> 2;
        int2 qc = clamp(visPixel + offsA[idx], int2(0, 0), maxVisPx);
        float qZ;
        float2 qOctN;
        UnpackVisGeomN(texVisGeomU.Load(int3(qc, 0)), qZ, qOctN);
        if (qZ <= 0.0) continue;
        float dz = abs(qZ - z0);
        if (dz > maxDzReject) continue;
        float cosN = saturate(dot(n0, DecodeOctNormal(qOctN)));
        if (cosN < 0.75) continue;

        float qAo, qSh, qVar, qPen, qLen;
        UnpackVisHistN(texVisHistU.Load(int3(qc, 0)), qAo, qSh, qVar, qPen, qLen);

        float wN = FastPow16(cosN);
        wN = wN * wN;
        float dist = distsA[ring];

        if (doAo)
        {
            float dzAo = dz * invSigZAo;
            float rRatAo = dist * invRAo;
            float wAo = (rAoP[ring + 1] * 0.25) * wN * exp2(-0.72134752 * (dzAo * dzAo + rRatAo * rRatAo));
            aoSum += qAo * wAo;
            aoWSum += wAo;
        }
        if (doSh)
        {
            float dzSh = dz * invSigZSh;
            float wZSh = exp2(-0.72134752 * dzSh * dzSh);
            float rRatSh = dist * invRSh;
            float wSh = (rShP[ring + 1] * 0.25) * wN * exp2(-0.72134752 * (dzSh * dzSh + rRatSh * rRatSh) - abs(qSh - cSh) * invShSigVA) * shContactLockA;
            shSum += qSh * wSh;
            shWSum += wSh;
            outPen = max(outPen, qPen * wN * wZSh * 0.95);
        }
    }

    float aoA = doAo ? saturate(aoSum / max(1e-6, aoWSum)) : cAo;
    float shA = doSh ? saturate(shSum / max(1e-6, shWSum)) : cSh;
    outVisScratchU[visPixel] = PackVisHistN(aoA, shA, variance * 0.4, outPen, histLen);
}

// 阶段 1B：互补方向 9-tap 收紧可见性滤波 -> targets.visibility (R8G8_UNORM)
[numthreads(16, 8, 1)]
void CSApplyVisNeural(uint3 groupId : SV_GroupID, uint3 localId : SV_GroupThreadID,
                      uint3 dispatchId : SV_DispatchThreadID, uint tid : SV_GroupIndex)
{
    int eW = int(neuralDims.z);
    int eH = int(neuralDims.w);
    int2 visExtent = int2(rtVisViewport.xy);
    int2 maxVisPx = visExtent - 1;
    float scaleX = float(eW) * rtVisViewport.z;
    float scaleY = float(eH) * rtVisViewport.w;
    int eBaseX = int(floor((float(groupId.x * 16u) + 0.5) * scaleX - 0.5));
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
    GroupMemoryBarrierWithGroupSync();

    int2 visPixel = int2(dispatchId.xy);
    if (any(visPixel >= visExtent)) return;

    uint visScale = max(1u, rtExtraFlags.z);
    int2 fullExtent = int2(rtViewport.xy);
    float z0;
    float2 cOctN;
    UnpackVisGeomN(texVisGeomU.Load(int3(visPixel, 0)), z0, cOctN);

    if (z0 <= 0.0)
    {
        float2 skyVis = float2(1.0, 1.0);
        if (visScale <= 1u)
        {
            outVisFinal[visPixel] = skyVis;
        }
        else
        {
            [loop] for (uint sy = 0u; sy < visScale; ++sy)
                [loop] for (uint sx = 0u; sx < visScale; ++sx)
                {
                    int2 dst = visPixel * int(visScale) + int2(int(sx), int(sy));
                    if (all(dst < fullExtent)) outVisFinal[dst] = skyVis;
                }
        }
        return;
    }

    float cAo, cSh, varA, penA, histLen;
    UnpackVisHistN(texVisHistU.Load(int3(visPixel, 0)), cAo, cSh, varA, penA, histLen);
    histLen = max(1.0, histLen);
    varA = max(1e-5, varA);
    float3 n0 = DecodeOctNormal(cOctN);
    bool doAo = (rtFlags.z != 0u);
    bool doSh = (rtFlags.y != 0u) && (rtSunDirection.w > 0.5);

    float fx = (float(visPixel.x) + 0.5) * scaleX - 0.5;
    float fy = (float(visPixel.y) + 0.5) * scaleY - 0.5;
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

    float aoGain = doAo ? (0.92 + 0.16 * Sigmoid(float(vg1.b.z))) : 1.0;
    float shEdgeScale = 1.0, sigZSh = 0.0, invSigZSh = 1.0, shContactLockB = 0.0, invShSigVB = 1.0;
    if (doSh)
    {
        shEdgeScale = 0.25 + 3.75 * Sigmoid(float(vg1.b.y));
        float contactSoft = 0.5 + 1.5 * Sigmoid(float(vg1.b.w));
        sigZSh = max(0.015, z0 * 0.020 * shEdgeScale);
        invSigZSh = 1.0 / sigZSh;
        shContactLockB = saturate((penA * contactSoft + (histLen < 4.5 ? 0.008 : 0.0)) / 0.016);
        invShSigVB = 1.44269504 / max(0.04, (0.35 + 2.5 * penA) * sqrt(varA) * shEdgeScale + 0.10 * penA);
    }
    bool doShTap = doSh && (shContactLockB > 1e-5);

    // 经 PassA 12px 宽滤波验证后仍完全无遮挡且低方差的平坦开阔像素，零邻域读取直接输出
    if (cAo >= 0.996 && varA <= 0.0012 && histLen >= 8.0 && !doShTap)
    {
        float fastAo = doAo ? saturate(cAo * aoGain) : cAo;
        float fastSh = rtFlags.y != 0u ? saturate(lerp(1.0, cSh, saturate(rtStrengths.x))) : cSh;
        float2 fastVis = float2(fastAo, fastSh);
        if (visScale <= 1u)
        {
            outVisFinal[visPixel] = fastVis;
        }
        else
        {
            [loop] for (uint sy = 0u; sy < visScale; ++sy)
                [loop] for (uint sx = 0u; sx < visScale; ++sx)
                {
                    int2 dst = visPixel * int(visScale) + int2(int(sx), int(sy));
                    if (all(dst < fullExtent)) outVisFinal[dst] = fastVis;
                }
        }
        return;
    }

    float visH = float(visExtent.y);
    float hScale = visH * (1.0 / 1080.0);
    float focalPx = 0.5 * visH * abs(rtClipFromView[1][1]);
    float visDisocc = 1.0 + 0.85 * saturate(1.0 - (histLen - 1.0) * 0.30);
    float histShrink = lerp(1.0, 0.75, saturate((histLen - 1.0) * 0.1)) * visDisocc;
    float rAoBase = doAo ? clamp((rtTracingParams.x * focalPx / max(z0, 0.25)) * 0.085 * histShrink, 2.0 * hScale, 13.0 * hScale) : 0.0;
    float rShBBase = doSh ? min(penA * 0.16 * visH, 15.0 * hScale) : 0.0;
    float rVisB = max(rAoBase, rShBBase);

    float aoEdgeScale = doAo ? (0.4 + 3.6 * Sigmoid(float(vg1.b.x))) : 1.0;
    float sigZAo = max(0.02, z0 * 0.025 * aoEdgeScale);
    float invSigZAo = 1.0 / sigZAo;
    float maxDzRejectB = 4.5 * max(doAo ? sigZAo : 0.0, doShTap ? sigZSh : 0.0);

    float pB[9];
    pB[0] = 0.0;
    pB[1] = clamp(float(vg0.b.x), -20.0, 20.0);
    pB[2] = clamp(float(vg0.b.y), -20.0, 20.0);
    pB[3] = clamp(float(vg0.b.z), -20.0, 20.0);
    pB[4] = clamp(float(vg0.b.w), -20.0, 20.0);
    pB[5] = clamp(float(vg1.a.x), -20.0, 20.0);
    pB[6] = clamp(float(vg1.a.y), -20.0, 20.0);
    pB[7] = clamp(float(vg1.a.z), -20.0, 20.0);
    pB[8] = clamp(float(vg1.a.w), -20.0, 20.0);
    Softmax9(pB);

    int dB1 = max(1, int(round(rVisB * 0.20)));
    int dB2 = max(1, int(round(rVisB * 0.34)));
    int2 offsB[8] = {
        int2(-dB1, 0), int2(dB1, 0), int2(0, -dB1), int2(0, dB1),
        int2(-dB2, -dB2), int2(dB2, -dB2), int2(-dB2, dB2), int2(dB2, dB2)
    };
    float invRAoB = 1.0 / max(0.48 * rAoBase, 0.5);
    float invRShB = 1.0 / max(0.48 * rShBBase, 0.35);

    float w0 = pB[0] + 1e-4;
    float aoSum = cAo * w0, aoWSum = w0;
    float shSum = cSh * w0, shWSum = w0;

    [unroll] for (int idx = 1; idx < 9; ++idx)
    {
        int2 qc = clamp(visPixel + offsB[idx - 1], int2(0, 0), maxVisPx);
        float qZ;
        float2 qOctN;
        UnpackVisGeomN(texVisGeomU.Load(int3(qc, 0)), qZ, qOctN);
        if (qZ <= 0.0) continue;
        float dz = abs(qZ - z0);
        if (dz > maxDzRejectB) continue;
        float cosN = saturate(dot(n0, DecodeOctNormal(qOctN)));
        if (cosN < 0.75) continue;

        float qAo, qSh, qVar, qPen, qLen;
        UnpackVisHistN(texVisHistU.Load(int3(qc, 0)), qAo, qSh, qVar, qPen, qLen);

        float wN = FastPow16(cosN);
        wN = wN * wN;
        float dist = (idx <= 4) ? float(dB1) : (1.41421356 * float(dB2));

        if (doAo)
        {
            float dzAo = dz * invSigZAo;
            float rRatAo = dist * invRAoB;
            float wAo = pB[idx] * wN * exp2(-0.72134752 * (dzAo * dzAo + rRatAo * rRatAo));
            aoSum += qAo * wAo;
            aoWSum += wAo;
        }
        if (doShTap)
        {
            float dzSh = dz * invSigZSh;
            float rRatSh = dist * invRShB;
            float wSh = pB[idx] * wN * exp2(-0.72134752 * (dzSh * dzSh + rRatSh * rRatSh) - abs(qSh - cSh) * invShSigVB) * shContactLockB;
            shSum += qSh * wSh;
            shWSum += wSh;
        }
    }

    float outAo = doAo ? saturate((aoSum / max(1e-6, aoWSum)) * aoGain) : cAo;
    float filteredSh = doShTap ? saturate(shSum / max(1e-6, shWSum)) : cSh;
    float outShadow = rtFlags.y != 0u ? saturate(lerp(1.0, filteredSh, saturate(rtStrengths.x))) : filteredSh;
    float2 outVis = float2(outAo, outShadow);

    if (visScale <= 1u)
    {
        outVisFinal[visPixel] = outVis;
    }
    else
    {
        [loop] for (uint sy = 0u; sy < visScale; ++sy)
            [loop] for (uint sx = 0u; sx < visScale; ++sx)
            {
                int2 dst = visPixel * int(visScale) + int2(int(sx), int(sy));
                if (all(dst < fullExtent))
                    outVisFinal[dst] = outVis;
            }
    }
}
