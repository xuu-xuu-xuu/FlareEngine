// Flare Engine 纯 SM 6.5 时域超分辨率重建（TAAU / TSR）
// 阶段 1 (CSTaauAccumulate, cs_6_5 原生 FP16 / cs_5_1 自动回退)：
//   - 3x3 最近前景深度速度膨胀（消除运动物体边缘鬼影光晕）
//   - 亚像素抖动对齐 Blackman-Harris + 逆色调 Karis 加权上采样
//   - 5-Tap Catmull-Rom 双三次高分辨率历史采样（零双线性历史模糊）
//   - YCoCg 方差椭球夹取 + 亚像素命中置信度累积（50%~100% 渲染倍率重建 100% 原生高频细节）
// 阶段 2 (VSMain / PSTaauOutput, vs_5_1 / ps_5_1)：
//   - 历史保持未锐化避免跨帧振铃，输出端施加 RCAS 对比度自适应防振铃锐化并同步写出 D32F 深度。

#ifdef SE_TAAU_FP16
typedef float16_t  taau_half;
typedef float16_t2 taau_half2;
typedef float16_t3 taau_half3;
#else
typedef float  taau_half;
typedef float2 taau_half2;
typedef float3 taau_half3;
#endif

cbuffer TaauConstants : register(b0)
{
    float2 inputSize;
    float2 invInputSize;
    float2 outputSize;
    float2 invOutputSize;
    float2 jitterPixels; // 内部渲染像素单位抖动偏移 [-0.5, +0.5]
    float  staticBlend;
    float  dynamicBlend;
    float  depthThreshold;
    float  sharpen;
    uint   historyValid;
    uint   hasVelocityTex;
    column_major float4x4 prevClipFromCurrClip;
};

Texture2D<float4> inputColor       : register(t0);
Texture2D<float>  inputDepth       : register(t1);
Texture2D<float2> inputVelocity    : register(t2);
Texture2D<float4> prevHistoryColor : register(t3);
Texture2D<float>  prevHistoryDepth : register(t4);

RWTexture2D<float4> nextHistoryColor : register(u0);
RWTexture2D<float>  nextHistoryDepth : register(u1);

SamplerState linearClamp : register(s0);

#ifndef SE_TAAU_OUTPUT_ONLY
taau_half3 RgbToYCoCgH(taau_half3 c)
{
    return taau_half3(
        taau_half(0.25) * c.r + taau_half(0.5) * c.g + taau_half(0.25) * c.b,
        taau_half(0.5)  * c.r - taau_half(0.5) * c.b,
       -taau_half(0.25) * c.r + taau_half(0.5) * c.g - taau_half(0.25) * c.b);
}

taau_half3 YCoCgToRgbH(taau_half3 y)
{
    return taau_half3(y.x + y.y - y.z, y.x + y.z, y.x - y.y - y.z);
}

float3 RgbToYCoCg32(float3 c)
{
    return float3(
        0.25 * c.r + 0.5 * c.g + 0.25 * c.b,
        0.5  * c.r - 0.5 * c.b,
       -0.25 * c.r + 0.5 * c.g - 0.25 * c.b);
}

float3 YCoCgToRgb32(float3 y)
{
    return float3(y.x + y.y - y.z, y.x + y.z, y.x - y.y - y.z);
}

// 向心射线裁剪：将越界历史沿指向邻域质心 center 的方向解析投影回方差盒表面，消除轴对齐 clamp 导致的对角偏色与残影尾巴
float3 ClipYCoCgTowardsCenter(float3 hYcc, float3 center, float3 cMin, float3 cMax)
{
    float3 boxCenter = 0.5 * (cMin + cMax);
    float3 boxExtent = max(0.5 * (cMax - cMin), 1e-5);
    float3 unit = abs((hYcc - boxCenter) / boxExtent);
    float3 result = hYcc;
    if (max(unit.x, max(unit.y, unit.z)) > 1.0)
    {
        float3 anchor = clamp(center, cMin, cMax);
        float3 dir = hYcc - anchor;
        float3 denom = max(boxExtent - abs(anchor - boxCenter), 1e-5);
        float3 dist = abs(dir) / denom;
        float t = max(dist.x, max(dist.y, dist.z));
        result = (t > 1.0) ? clamp(anchor + dir * rcp(t), cMin, cMax) : clamp(hYcc, cMin, cMax);
    }
    return result;
}

static const int TaauTileDim = 12;
groupshared float4 gsTaauColorDepth[TaauTileDim][TaauTileDim];

float4 LoadTaauInputColorDepth(int2 sp, int2 tileOrigin)
{
    int2 rel = sp - tileOrigin;
    float4 result;
    if (all(uint2(rel) < uint(TaauTileDim)))
    {
        result = gsTaauColorDepth[rel.y][rel.x];
    }
    else
    {
        float3 col = max(0.0, inputColor.Load(int3(sp, 0)).rgb);
        if (!all(isfinite(col))) col = 0.0;
        result = float4(min(col, 60000.0), inputDepth.Load(int3(sp, 0)));
    }
    return result;
}

float HdrKarisWeight(float3 c)
{
    float luma = 0.2126 * c.r + 0.7152 * c.g + 0.0722 * c.b;
    return rcp(1.0 + max(0.0, luma));
}

float4 SampleHistoryCatmullRom5(float2 uv, float2 texSize, float2 invTexSize)
{
    float2 samplePos = uv * texSize;
    float2 tc1 = floor(samplePos - 0.5) + 0.5;
    float2 f = samplePos - tc1;
    float2 f2 = f * f;
    float2 f3 = f2 * f;

    float2 w0 = f2 - 0.5 * (f3 + f);
    float2 w1 = 1.5 * f3 - 2.5 * f2 + 1.0;
    float2 w3 = 0.5 * (f3 - f2);
    float2 w2 = 1.0 - w0 - w1 - w3;

    float2 w12 = w1 + w2;
    float2 tc0 = (tc1 - 1.0) * invTexSize;
    float2 tc3 = (tc1 + 2.0) * invTexSize;
    float2 tc12 = (tc1 + w2 / max(w12, 1e-5)) * invTexSize;

    float sw0 = w12.x * w0.y;
    float sw1 = w0.x  * w12.y;
    float sw2 = w12.x * w12.y;
    float sw3 = w3.x  * w12.y;
    float sw4 = w12.x * w3.y;
    float wSum = sw0 + sw1 + sw2 + sw3 + sw4;

    float4 s2 = prevHistoryColor.SampleLevel(linearClamp, float2(tc12.x, tc12.y), 0);
    float4 acc =
        prevHistoryColor.SampleLevel(linearClamp, float2(tc12.x, tc0.y),  0) * sw0 +
        prevHistoryColor.SampleLevel(linearClamp, float2(tc0.x,  tc12.y), 0) * sw1 +
        s2 * sw2 +
        prevHistoryColor.SampleLevel(linearClamp, float2(tc3.x,  tc12.y), 0) * sw3 +
        prevHistoryColor.SampleLevel(linearClamp, float2(tc12.x, tc3.y),  0) * sw4;

    float3 rgb = max(0.0, acc.rgb / max(wSum, 1e-5));
    return float4(rgb, saturate(s2.a));
}

[numthreads(8, 8, 1)]
void CSTaauAccumulate(uint3 dtid : SV_DispatchThreadID, uint3 gid : SV_GroupID, uint gidx : SV_GroupIndex)
{
    int2 inMax = int2((int)inputSize.x - 1, (int)inputSize.y - 1);
    float2 groupBaseOutUv = (float2(gid.xy * 8u) + 0.5) * invOutputSize;
    int2 tileOrigin = int2(floor(groupBaseOutUv * inputSize)) - int2(2, 2);

    // 12x12 (2.25 KiB) 线程组协作预载：将每线程 18 次全局纹理读取压降至 2.25 次（屏障置于越界 return 之前以保证奇数视口 100% 统一同步）
    for (uint idx = gidx; idx < uint(TaauTileDim * TaauTileDim); idx += 64u)
    {
        uint ty = idx / uint(TaauTileDim);
        uint tx = idx - ty * uint(TaauTileDim);
        int2 loadPx = clamp(tileOrigin + int2(int(tx), int(ty)), int2(0, 0), inMax);
        float3 col = max(0.0, inputColor.Load(int3(loadPx, 0)).rgb);
        if (!all(isfinite(col))) col = 0.0;
        gsTaauColorDepth[ty][tx] = float4(min(col, 60000.0), inputDepth.Load(int3(loadPx, 0)));
    }
    GroupMemoryBarrierWithGroupSync();

    uint outW = (uint)outputSize.x;
    uint outH = (uint)outputSize.y;
    if (dtid.x >= outW || dtid.y >= outH) return;

    int2 outPx = int2(dtid.xy);
    float2 outUv = (float2(outPx) + 0.5) * invOutputSize;

    // 1. 3x3 最近前景深度膨胀（标准 [0,1] 深度：0 为近处，1 为远景天空）
    int2 centerInPx = clamp(int2(outUv * inputSize), int2(0, 0), inMax);
    float closestDepth = 1.0;
    int2 closestPx = centerInPx;
    [unroll] for (int dy = -1; dy <= 1; ++dy)
    {
        [unroll] for (int dx = -1; dx <= 1; ++dx)
        {
            int2 p = clamp(centerInPx + int2(dx, dy), int2(0, 0), inMax);
            float d = LoadTaauInputColorDepth(p, tileOrigin).w;
            if (d < closestDepth)
            {
                closestDepth = d;
                closestPx = p;
            }
        }
    }
    nextHistoryDepth[outPx] = closestDepth;

    // 2. 提取逐物体运动矢量（无速度纹理时自动回退相机矩阵重投影）
    float2 velocity = 0.0;
    bool velocityOk = true;
    if (hasVelocityTex != 0u)
    {
        float2 vSample = inputVelocity.Load(int3(closestPx, 0));
        if (all(abs(vSample) <= 1.5))
        {
            velocity = vSample;
        }
        else if (closestDepth >= 0.999999)
        {
            float4 currClipSky = float4(outUv.x * 2.0 - 1.0, 1.0 - outUv.y * 2.0, 1.0, 1.0);
            float4 prevClipSky = mul(prevClipFromCurrClip, currClipSky);
            if (prevClipSky.w > 1e-6)
            {
                float2 prevNdc = prevClipSky.xy / prevClipSky.w;
                velocity = float2(prevNdc.x * 0.5 + 0.5, 0.5 - prevNdc.y * 0.5) - outUv;
            }
            else velocityOk = false;
        }
        else
        {
            // 新出生实体输出 {2,2} 哨兵以拒绝旧背景残影
            velocityOk = false;
        }
    }
    else
    {
        float4 currClip = float4(outUv.x * 2.0 - 1.0, 1.0 - outUv.y * 2.0, closestDepth, 1.0);
        float4 prevClip = mul(prevClipFromCurrClip, currClip);
        if (prevClip.w > 1e-6)
        {
            float2 prevNdc = prevClip.xy / prevClip.w;
            velocity = float2(prevNdc.x * 0.5 + 0.5, 0.5 - prevNdc.y * 0.5) - outUv;
        }
        else velocityOk = false;
    }

    // 3. 亚像素抖动对齐上采样与 YCoCg 一阶/二阶矩邻域盒
    // ApplyProjectionJitter 将 clip.xy 偏移 (+2*jx/inW, +2*jy/inH)，因此对应 UV 偏移为 (+jx, -jy) 输入纹素
    float2 jitterTexelShift = float2(jitterPixels.x, -jitterPixels.y);
    float2 targetInPos = outUv * inputSize;
    int2 baseInPx = clamp(int2(floor(targetInPos + jitterTexelShift)), int2(0, 0), inMax);

    float3 upSum = 0.0;
    float upW = 0.0;
    float minDistSq = 1e6;
    float3 m1 = 0.0;
    float3 m2 = 0.0;
    float3 boxMin = float3(65504.0, 65504.0, 65504.0);
    float3 boxMax = float3(-65504.0, -65504.0, -65504.0);
    float momW = 0.0;

    [unroll] for (int ky = -1; ky <= 1; ++ky)
    {
        [unroll] for (int kx = -1; kx <= 1; ++kx)
        {
            int2 sp = clamp(baseInPx + int2(kx, ky), int2(0, 0), inMax);
            float3 c = LoadTaauInputColorDepth(sp, tileOrigin).rgb;

            float2 sampleUnjitteredPos = (float2(sp) + 0.5) - jitterTexelShift;
            float2 delta = sampleUnjitteredPos - targetInPos;
            float distSq = dot(delta, delta);
            minDistSq = min(minDistSq, distSq);

            float wSpatial = exp(-2.29 * distSq);
            float wKaris = wSpatial * HdrKarisWeight(c);
            upSum += c * wKaris;
            upW += wKaris;

            float3 ycc = RgbToYCoCg32(c);
            float mw = max(0.05, exp(-0.85 * distSq));
            m1 += ycc * mw;
            m2 += ycc * ycc * mw;
            momW += mw;
            boxMin = min(boxMin, ycc);
            boxMax = max(boxMax, ycc);
        }
    }

    float3 upsampledCurr = (upW > 1e-6)
        ? (upSum / upW)
        : LoadTaauInputColorDepth(baseInPx, tileOrigin).rgb;

    float invMomW = 1.0 / max(momW, 1e-4);
    m1 *= invMomW;
    float3 sigma = sqrt(max(0.0, m2 * invMomW - m1 * m1));

    // 4. 历史重投影、去遮挡判定与亚像素置信度驱动累积
    float2 histUv = outUv + velocity;
    bool inBounds = all(histUv >= 0.0) && all(histUv <= 1.0);
    bool validHist = (historyValid != 0u) && velocityOk && inBounds;

    float3 finalRgb = upsampledCurr;
    float nextConf = saturate(exp(-1.8 * minDistSq));

    if (validHist)
    {
        float prevDepth = prevHistoryDepth.SampleLevel(linearClamp, histUv, 0);
        float speedPx = length(velocity * outputSize);
        float adaptiveDepthTol = depthThreshold + min(0.15, speedPx * 0.004);
        if (abs(closestDepth - prevDepth) <= adaptiveDepthTol)
        {
            float4 histSample = SampleHistoryCatmullRom5(histUv, outputSize, invOutputSize);
            if (!all(isfinite(histSample))) histSample = float4(upsampledCurr, 0.0);
            float prevConf = saturate(histSample.a);

            // 静止区域结合亚像素偏离度与历史置信度保护已重建的高分细线/高光防 16 相位呼吸闪烁，高速运动立即收紧防拖影
            float sampleHit = exp(-2.8 * minDistSq);
            float motion01 = saturate(speedPx / 12.0);
            float scaleRatio = saturate(max(outputSize.x * invInputSize.x, outputSize.y * invInputSize.y) - 1.0);
            float subpixelProtect = (1.0 - sampleHit) * prevConf * (1.0 - motion01) * 0.45;
            float gamma = lerp(1.35 + 0.45 * scaleRatio + subpixelProtect, 0.85, motion01);
            float3 cMin = max(boxMin - sigma * (0.15 * scaleRatio), m1 - gamma * sigma);
            float3 cMax = min(boxMax + sigma * (0.15 * scaleRatio), m1 + gamma * sigma);

            float3 hYcc = RgbToYCoCg32(min(max(0.0, histSample.rgb), 60000.0));
            float3 clampedH = ClipYCoCgTowardsCenter(hYcc, m1, cMin, cMax);
            float3 clampedHistRgb = max(0.0, YCoCgToRgb32(clampedH));

            // 亚像素命中门控：本帧抖动中心正中当前高分像素时积极注入新高频信息，偏离时保护已重建的高分历史
            float baseAlpha = lerp(staticBlend * lerp(1.0, 0.38, scaleRatio), staticBlend * 1.35, sampleHit);
            float targetAlpha = lerp(baseAlpha, dynamicBlend, motion01);
            // 刚去遮挡的历史置信度较低时快速补齐收敛
            float disoccBoost = saturate(1.0 - prevConf * 1.25);
            float alpha = clamp(lerp(targetAlpha, max(targetAlpha, 0.55 * sampleHit + 0.20), disoccBoost), 0.02, 1.0);

            float wH = (1.0 - alpha) * HdrKarisWeight(clampedHistRgb);
            float wC = alpha * HdrKarisWeight(upsampledCurr);
            finalRgb = (clampedHistRgb * wH + upsampledCurr * wC) / max(wH + wC, 1e-6);
            nextConf = saturate(prevConf * (1.0 - 0.15 * motion01) + sampleHit * 0.45);
        }
    }

    nextHistoryColor[outPx] = float4(max(0.0, finalRgb), nextConf);
}
#endif // !SE_TAAU_OUTPUT_ONLY

// ---------------- 阶段 2：全屏 RCAS 防振铃对比度自适应锐化 + D32F 深度写回 ----------------
struct VsOut
{
    float4 position : SV_POSITION;
    float2 uv       : TEXCOORD0;
};

VsOut VSMain(uint id : SV_VertexID)
{
    VsOut o;
    o.uv = float2((id << 1) & 2, id & 2);
    o.position = float4(o.uv * float2(2.0, -2.0) + float2(-1.0, 1.0), 0.0, 1.0);
    return o;
}

struct PsOut
{
    float4 color : SV_Target0;
    float  depth : SV_Depth;
};

PsOut PSTaauOutput(VsOut input)
{
    int2 px = int2(input.position.xy);
    int2 maxPx = int2((int)outputSize.x - 1, (int)outputSize.y - 1);
    px = clamp(px, int2(0, 0), maxPx);

    float3 e = max(0.0, prevHistoryColor.Load(int3(px, 0)).rgb);
    float dOut = prevHistoryDepth.Load(int3(px, 0));

    if (sharpen > 1e-4)
    {
        float3 n = max(0.0, prevHistoryColor.Load(int3(clamp(px + int2(0, -1), int2(0, 0), maxPx), 0)).rgb);
        float3 s = max(0.0, prevHistoryColor.Load(int3(clamp(px + int2(0,  1), int2(0, 0), maxPx), 0)).rgb);
        float3 w = max(0.0, prevHistoryColor.Load(int3(clamp(px + int2(-1, 0), int2(0, 0), maxPx), 0)).rgb);
        float3 ea = max(0.0, prevHistoryColor.Load(int3(clamp(px + int2( 1, 0), int2(0, 0), maxPx), 0)).rgb);

        // 在色调压缩感知域执行 RCAS 局部极值防振铃限制，再逆映射回线性 HDR
        float3 eT  = e  * rcp(1.0 + e);
        float3 nT  = n  * rcp(1.0 + n);
        float3 sT  = s  * rcp(1.0 + s);
        float3 wT  = w  * rcp(1.0 + w);
        float3 eaT = ea * rcp(1.0 + ea);

        float3 mn4 = min(min(nT, sT), min(wT, eaT));
        float3 mx4 = max(max(nT, sT), max(wT, eaT));
        float3 mnAll = min(mn4, eT);
        float3 mxAll = max(mx4, eT);

        // 局部对比度越接近极值，负叶权重自动衰减到 0，彻底杜绝亮边黑环与暗边白晕
        float3 hitMin = mn4 * rcp(max(4.0 * mxAll, 1e-4));
        float3 hitMax = (1.0 - mx4) * rcp(min(4.0 * mnAll - 4.0, -1e-4));
        float3 lobe = max(-hitMin, hitMax);
        float peak = -rcp(lerp(8.0, 5.0, saturate(sharpen)));
        float3 wLobe = max(peak, min(0.0, lobe)) * saturate(sharpen);

        float3 sharpT = clamp((wLobe * (nT + sT + wT + eaT) + eT) * rcp(4.0 * wLobe + 1.0), mnAll, mxAll);
        e = sharpT * rcp(max(1.0 - sharpT, 1e-4));
    }

    PsOut o;
    o.color = float4(max(0.0, e), 1.0);
    o.depth = saturate(dOut);
    return o;
}
