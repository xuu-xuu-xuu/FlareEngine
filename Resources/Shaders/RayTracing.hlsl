// FlareEngine DXR 1.1 混合硬件光线追踪着色器（内联 RayQuery + SVGF 时空联合降噪 + 物理能量守恒合成）。
// 包含两个独立阶段：
//   1. 不透明前可见性阶段：硬件光追方向光软阴影 + 硬件光追环境光遮蔽 (RTAO) -> 时域累积 -> À-Trous 小波滤波 -> RG16F 可见性图。
//   2. 不透明后间接光阶段：GGX VNDF 重要性采样反射 + 余弦半球单次弹射漫反射 GI（支持屏外几何重心插值与二次阴影光线）-> 时空降噪 -> 全分辨率双边升采样合成。

struct RTInstanceData
{
    float4 worldRow0;
    float4 worldRow1;
    float4 worldRow2;
    float4 normalRow0;     // xyz=法线矩阵行0, w=Alpha裁切阈值(<0表示完全不透明Opaque)
    float4 normalRow1;
    float4 normalRow2;
    float4 baseColor;      // rgb=线性基色乘子, a=不透明度
    float4 materialParams; // x=金属度, y=粗糙度, z=无光照自发光(0/1), w=双面(0/1)
    uint4 meshMeta;        // x=网格描述符槽(0..511 或 0xFFFFFFFF), y=顶点步长字节, z=索引数, w=贴图掩码(bit0=Albedo, bit1=MetallicRoughness)
};

struct RTPolymorphicLight
{
    float4 posRadius;     // Point/Spot: xyz=position, w=range; Rectangle: xyz=center, w=effectiveRange
    float4 radianceType;  // rgb=linear radiance, w=type (0=Point, 1=Spot, 2=Rectangle)
    float4 dirSoftRadius; // Point/Spot: xyz=spotDir, w=softRadius; Rectangle: xyz=halfU, w=area
    float4 aux0;          // Spot: x=innerCos, y=outerCos; Rectangle: xyz=halfV, w=0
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
    float4 rtSunDirection;      // xyz=指向太阳单位方向, w=方向光启用(0/1)
    float4 rtSunRadiance;       // rgb=太阳辐亮度, w=太阳角半径(rad)
    float4 rtSkyZenith;         // rgb=天顶色, w=环境贴图强度(0表示无环境贴图)
    float4 rtSkyHorizon;        // rgb=地平线色, w=cos(envYaw)
    float4 rtSkyGround;         // rgb=地面色, w=sin(envYaw)
    float4 rtStrengths;         // x=阴影强度, y=AO强度, z=反射强度, w=GI强度
    float4 rtTracingParams;     // x=AO半径, y=最远追踪距离, z=法线偏移, w=最大反射粗糙度
    float4 rtTemporalParams;    // x=历史混合权重, y=历史有效掩码(bit0=可见性, bit1=间接光), z=环境最大Mip, w=屏幕空间回退掩码(bit0=AO, bit1=Contact)
    uint4 rtFlags;              // x=帧号, y=阴影启用, z=AO启用, w=普通点光数
    uint4 rtIndirectFlags;      // x=反射启用, y=GI启用, z=TLAS实例数, w=局部聚光/点光数
    uint4 rtExtraFlags;         // x=denoiserMode(0=Raw,1=Svgf,2=Neural), y=captureFlags, z=visScale, w=cacheFrame
    float4 rtPointPosRange[8];
    float4 rtPointRadiance[8];
    float4 rtLocalPosRange[8];
    float4 rtLocalRadiance[8];
    float4 rtLocalDirection[8];
    float4 rtLocalCone[8];
};

cbuffer RayTracingPassConstants : register(b1, space0)
{
    uint4 rtPassParams; // x=stepSize, y=targetWidth, z=targetHeight, w=passIndex
};

#ifndef SE_RT_COMPOSITE_ONLY
RaytracingAccelerationStructure sceneTlas : register(t0, space0);
StructuredBuffer<RTInstanceData> rtInstances : register(t1, space0);
#endif

Texture2D<float> sceneDepth : register(t2, space0);
Texture2D<float2> sceneNormal : register(t3, space0);
Texture2D<float4> sceneMaterial : register(t4, space0);
Texture2D<float4> sourceHdr : register(t5, space0);
TextureCube<float4> sceneEnvironment : register(t6, space0);
Texture2D<float4> environmentBrdf : register(t7, space0);
Texture2D<float4> rtInputA : register(t8, space0);
Texture2D<float4> rtInputB : register(t9, space0);
Texture2D<float4> rtInputC : register(t10, space0);
Texture2D<float4> rtInputD : register(t11, space0);
Texture2D<float2> rtInputRgA : register(t12, space0);
Texture2D<float2> rtInputRgB : register(t13, space0);
Texture2D<float4> rtInputE : register(t14, space0);

#ifndef SE_RT_COMPOSITE_ONLY
Texture2D<uint> rtInputU0 : register(t15, space0);
Texture2D<uint> rtInputU1 : register(t16, space0);
Texture2D<float2> sceneVelocity : register(t17, space0);
StructuredBuffer<RTPolymorphicLight> rtLights : register(t18, space0);
Texture2D<uint2> rtReservoirIn : register(t19, space0);
ByteAddressBuffer rtGeomSrcVb : register(t20, space0);
ByteAddressBuffer rtGeomSkinPalette : register(t21, space0);

RWTexture2D<float4> rtOutA : register(u0, space0);
RWTexture2D<float4> rtOutB : register(u1, space0);
RWTexture2D<float4> rtOutC : register(u2, space0);
RWTexture2D<float2> rtVisibilityOut : register(u3, space0);
RWByteAddressBuffer rtRadianceCache : register(u4, space0);
RWTexture2D<uint> rtOutU0 : register(u5, space0);
RWTexture2D<uint> rtOutU1 : register(u6, space0);
RWTexture2D<uint2> rtReservoirOut : register(u7, space0);
RWByteAddressBuffer rtGeomDstVb : register(u8, space0);

static const uint MaxUniqueRtMeshes = 512u;
ByteAddressBuffer rtMeshVertices[512] : register(t0, space1);
Buffer<uint> rtMeshIndices[512] : register(t0, space2);
Texture2D<float4> rtMeshAlbedo[512] : register(t0, space3);
Texture2D<float4> rtMeshMr[512] : register(t0, space4);
#endif

SamplerState linearClampSampler : register(s0, space0);
SamplerState linearWrapSampler : register(s1, space0);

static const float Pi = 3.14159265359;

float3 SafeUnit(float3 v, float3 fallback)
{
    float lenSq = dot(v, v);
    return lenSq > 1e-10 ? v * rsqrt(lenSq) : fallback;
}

float2 EncodeOctNormal(float3 n)
{
    n /= max(1e-6, abs(n.x) + abs(n.y) + abs(n.z));
    float2 enc = n.xy;
    if (n.z < 0.0)
        enc = (1.0 - abs(enc.yx)) * float2(enc.x < 0.0 ? -1.0 : 1.0, enc.y < 0.0 ? -1.0 : 1.0);
    return enc;
}

float3 DecodeOctNormal(float2 packed)
{
    float3 n = float3(packed, 1.0 - abs(packed.x) - abs(packed.y));
    if (n.z < 0.0)
        n.xy = (1.0 - abs(n.yx)) * float2(n.x < 0.0 ? -1.0 : 1.0, n.y < 0.0 ? -1.0 : 1.0);
    return SafeUnit(n, float3(0.0, 1.0, 0.0));
}

float2 FullUv(int2 pixel)
{
    return (float2(pixel) + 0.5) * rtViewport.zw;
}

float3 ViewPosAt(float2 uv, float depth)
{
    float4 clipPos = float4(uv * float2(2.0, -2.0) + float2(-1.0, 1.0), depth, 1.0);
    float4 viewPos = mul(rtViewFromClip, clipPos);
    return viewPos.xyz / (abs(viewPos.w) > 1e-8 ? viewPos.w : 1e-8);
}

float3 WorldPosFromView(float3 viewPos)
{
    return mul(rtWorldFromView, float4(viewPos, 1.0)).xyz;
}

bool ProjectWorldToUv(float3 worldPos, out float2 uv, out float viewDepth)
{
    float3 vp = mul(rtViewFromWorld, float4(worldPos, 1.0)).xyz;
    viewDepth = -vp.z;
    float4 clip = mul(rtClipFromView, float4(vp, 1.0));
    uv = clip.xy / max(clip.w, 1e-7) * float2(0.5, -0.5) + 0.5;
    return clip.w > 1e-6 && clip.z >= 0.0 && clip.z <= clip.w && all(uv >= 0.0) && all(uv < 1.0);
}

void BuildOrthonormalBasis(float3 n, out float3 t, out float3 b)
{
    float signZ = n.z >= 0.0 ? 1.0 : -1.0;
    float a = -1.0 / (signZ + n.z);
    float d = n.x * n.y * a;
    t = float3(1.0 + signZ * n.x * n.x * a, signZ * d, -signZ * n.x);
    b = float3(d, signZ + n.y * n.y * a, -n.y);
}

uint HashPixel(uint2 p, uint salt)
{
    uint n = p.x * 0x9E3779B9u + p.y * 0x85EBCA6Bu + salt * 0xC2B2AE35u;
    n ^= n >> 16;
    n *= 0x7FEB352Du;
    n ^= n >> 15;
    n *= 0x846CA68Bu;
    n ^= n >> 16;
    return n;
}

float2 SampleSequence2D(uint2 pixel, uint frameIdx, uint dimension)
{
    // R2 准蒙特卡洛低差异序列配合像素级哈希旋转，移除 256 周期上限以支持 512~1024 SPP 真值收敛。
    const float2 r2Alpha = float2(0.754877666, 0.569840291);
    uint h = HashPixel(pixel, dimension * 37u + 11u);
    float2 shift = float2((h & 0xFFFFu) / 65536.0, ((h >> 16) & 0xFFFFu) / 65536.0);
    return frac(shift + float((frameIdx + dimension * 17u) & 65535u) * r2Alpha);
}

float3 SampleCosineHemisphere(float2 u, float3 normal)
{
    float r = sqrt(u.x);
    float phi = 2.0 * Pi * u.y;
    float3 localDir = float3(r * cos(phi), r * sin(phi), sqrt(max(0.0, 1.0 - u.x)));
    float3 t, b;
    BuildOrthonormalBasis(normal, t, b);
    return SafeUnit(t * localDir.x + b * localDir.y + normal * localDir.z, normal);
}

// Heitz 2018 GGX 可见法线分布函数 (VNDF) 采样，消除掠射角高粗糙度镜面伪影与能量损失。
float3 SampleGgxVndf(float3 viewLocal, float alpha, float2 u)
{
    float3 vh = SafeUnit(float3(alpha * viewLocal.x, alpha * viewLocal.y, viewLocal.z), float3(0.0, 0.0, 1.0));
    float lensq = vh.x * vh.x + vh.y * vh.y;
    float3 t1 = lensq > 1e-7 ? float3(-vh.y, vh.x, 0.0) * rsqrt(lensq) : float3(1.0, 0.0, 0.0);
    float3 t2 = cross(vh, t1);
    float r = sqrt(u.x);
    float phi = 2.0 * Pi * u.y;
    float p1 = r * cos(phi);
    float p2 = r * sin(phi);
    float s = 0.5 * (1.0 + vh.z);
    p2 = (1.0 - s) * sqrt(max(0.0, 1.0 - p1 * p1)) + s * p2;
    float3 nh = p1 * t1 + p2 * t2 + sqrt(max(0.0, 1.0 - p1 * p1 - p2 * p2)) * vh;
    return SafeUnit(float3(alpha * nh.x, alpha * nh.y, max(1e-5, nh.z)), float3(0.0, 0.0, 1.0));
}

float3 EvaluateEnvironmentOrSky(float3 worldDir, float mipFraction)
{
    if (rtSkyZenith.w > 0.0)
    {
        float cosYaw = rtSkyHorizon.w;
        float sinYaw = rtSkyGround.w;
        float3 envDir = float3(cosYaw * worldDir.x - sinYaw * worldDir.z, worldDir.y, sinYaw * worldDir.x + cosYaw * worldDir.z);
        return sceneEnvironment.SampleLevel(linearClampSampler, envDir, saturate(mipFraction) * rtTemporalParams.z).rgb * rtSkyZenith.w;
    }
    float y = clamp(worldDir.y, -1.0, 1.0);
    float3 sky = y >= 0.0
        ? lerp(rtSkyHorizon.rgb, rtSkyZenith.rgb, pow(y, 0.65))
        : lerp(rtSkyHorizon.rgb, rtSkyGround.rgb, pow(-y, 0.75));
    if (rtSunDirection.w > 0.5 && mipFraction < 0.15)
    {
        float cosSun = dot(worldDir, rtSunDirection.xyz);
        float cosRadius = cos(max(0.004, rtSunRadiance.w));
        if (cosSun >= cosRadius)
            sky += rtSunRadiance.rgb * smoothstep(cosRadius * 0.999, 1.0, cosSun);
    }
    return max(sky, 0.0);
}

int2 VisSubOffset(int scale, uint frameIdx)
{
    if (scale <= 1) return int2(0, 0);
    uint phase = ((rtExtraFlags.y & 1u) != 0u) ? ((rtExtraFlags.y >> 2u) & 3u) : (frameIdx & 3u);
    int2 sub = int2(int(phase & 1u), int((phase >> 1u) & 1u));
    if (scale >= 4) sub *= (scale / 2);
    return sub;
}

int2 VisToFullPixel(int2 visPixel, uint frameIdx)
{
    int scale = max(1, int(rtExtraFlags.z));
    int2 fullExtent = int2(rtViewport.xy);
    return min(visPixel * scale + VisSubOffset(scale, frameIdx), fullExtent - 1);
}

int2 HalfToFullPixel(int2 halfPixel, uint frameIdx)
{
    // 动态适配 2x（原生）或 4x（SSAA 超采样）子像素映射，支持采集模式锁定相位避免半像素错位。
    int2 scale = max(int2(1, 1), int2(round(rtViewport.xy * rtHalfViewport.zw)));
    uint phase = ((rtExtraFlags.y & 1u) != 0u) ? ((rtExtraFlags.y >> 2u) & 3u) : (frameIdx & 3u);
    int2 sub = int2(int(phase & 1u), int((phase >> 1u) & 1u));
    if (scale.x >= 4) sub *= 2;
    return min(halfPixel * scale + sub, int2(rtViewport.xy) - 1);
}

float Luminance(float3 c)
{
    return dot(c, float3(0.2126, 0.7152, 0.0722));
}

bool UnpackSceneMaterial(float4 raw, out float3 albedo, out float metal, out float rough)
{
    uint packed = uint(round(saturate(raw.a) * 255.0));
    bool isLit = (packed != 0u);
    uint code = isLit ? min(packed - 1u, 247u) : 0u;
    albedo = isLit ? (raw.rgb * raw.rgb) : float3(0.0, 0.0, 0.0);
    metal = isLit ? (float(code / 31u) * (1.0 / 7.0)) : 0.0;
    rough = isLit ? (0.045 + float(code % 31u) * (0.955 / 30.0)) : 0.5;
    return isLit;
}

bool UnpackSceneRoughness(float rawA, out float rough)
{
    uint packed = uint(round(saturate(rawA) * 255.0));
    bool isLit = (packed != 0u);
    uint code = isLit ? min(packed - 1u, 247u) : 0u;
    rough = isLit ? (0.045 + float(code % 31u) * (0.955 / 30.0)) : 0.5;
    return isLit;
}

float2 PackHitOct2(float2 oct)
{
    if (oct.x > 1.5) return float2(0.0, 0.0);
    return (round(saturate(oct * 0.5 + 0.5) * 254.0) + 1.0) * (1.0 / 255.0);
}

float4 PackHitNorm4(float2 giOct, float2 specOct)
{
    return float4(PackHitOct2(giOct), PackHitOct2(specOct));
}

float4 UnpackHitNorm4(float4 raw)
{
    float2 giOct = (raw.x < (0.5 / 255.0)) ? float2(2.0, 2.0) : ((raw.xy * 255.0 - 1.0) * (1.0 / 127.0) - 1.0);
    float2 spOct = (raw.z < (0.5 / 255.0)) ? float2(2.0, 2.0) : ((raw.zw * 255.0 - 1.0) * (1.0 / 127.0) - 1.0);
    return float4(giOct, spOct);
}

float4 PackIndMoments(float2 octN, float histLen, float varEst)
{
    return float4(saturate(octN * 0.5 + 0.5),
                  saturate(histLen * (1.0 / 24.0)),
                  saturate(sqrt(max(0.0, varEst) * 0.25)));
}

void UnpackIndMoments(float4 raw, out float3 worldN, out float histLen, out float varEst)
{
    worldN = DecodeOctNormal(raw.xy * 2.0 - 1.0);
    histLen = raw.z * 24.0;
    varEst = (raw.w * raw.w) * 4.0;
}

#ifndef SE_RT_COMPOSITE_ONLY

bool EvaluateCandidateAlphaMask(uint instId, uint primIdx, float2 bary)
{
    if (instId >= rtIndirectFlags.z) return true;
    RTInstanceData inst = rtInstances[instId];
    float cutoff = inst.normalRow0.w;
    if (cutoff < 0.0) return true;
    if (cutoff > 1.0) return false;
    float alpha = inst.baseColor.a;
    uint slot = inst.meshMeta.x;
    uint stride = inst.meshMeta.y;
    if (slot < MaxUniqueRtMeshes && stride >= 32u && (primIdx * 3u + 2u) < inst.meshMeta.z && (inst.meshMeta.w & 1u) != 0u)
    {
        uint i0 = rtMeshIndices[NonUniformResourceIndex(slot)].Load(primIdx * 3u + 0u);
        uint i1 = rtMeshIndices[NonUniformResourceIndex(slot)].Load(primIdx * 3u + 1u);
        uint i2 = rtMeshIndices[NonUniformResourceIndex(slot)].Load(primIdx * 3u + 2u);
        float b0 = 1.0 - bary.x - bary.y;
        float2 uv0 = asfloat(rtMeshVertices[NonUniformResourceIndex(slot)].Load2(i0 * stride + 24u));
        float2 uv1 = asfloat(rtMeshVertices[NonUniformResourceIndex(slot)].Load2(i1 * stride + 24u));
        float2 uv2 = asfloat(rtMeshVertices[NonUniformResourceIndex(slot)].Load2(i2 * stride + 24u));
        float2 hitUv = b0 * uv0 + bary.x * uv1 + bary.y * uv2;
        alpha *= rtMeshAlbedo[NonUniformResourceIndex(slot)].SampleLevel(linearWrapSampler, hitUv, 0.0).a;
    }
    return alpha >= cutoff;
}

bool TraceAnyHitShadow(float3 origin, float3 direction, float maxDist)
{
    RayDesc ray;
    ray.Origin = origin;
    ray.Direction = direction;
    ray.TMin = 0.002;
    ray.TMax = maxDist;

    RayQuery<RAY_FLAG_ACCEPT_FIRST_HIT_AND_END_SEARCH | RAY_FLAG_SKIP_PROCEDURAL_PRIMITIVES> q;
    q.TraceRayInline(sceneTlas, RAY_FLAG_NONE, 0x02u, ray);
    while (q.Proceed())
    {
        if (q.CandidateType() == CANDIDATE_NON_OPAQUE_TRIANGLE)
        {
            if (EvaluateCandidateAlphaMask(q.CandidateInstanceID(), q.CandidatePrimitiveIndex(), q.CandidateTriangleBarycentrics()))
                q.CommitNonOpaqueTriangleHit();
        }
    }
    return q.CommittedStatus() == COMMITTED_TRIANGLE_HIT;
}

// 世界空间多弹射哈希辐射缓存（65536 槽 × 16B = 1 MiB，常驻 L2 缓存，零浮点原子依赖）。
static const uint RadianceCacheMask = 65535u;

void ComputeRadianceCacheKey(float3 worldPos, float3 normal, float viewDist, out uint slot, out uint tag)
{
    float3 camWorld = mul(rtWorldFromView, float4(0.0, 0.0, 0.0, 1.0)).xyz;
    float camDist = length(worldPos - camWorld);
    float lod = clamp(floor(log2(max(1.0, camDist * 0.15))), 0.0, 5.0);
    float cellSize = 0.35 * exp2(lod);
    int3 cell = int3(floor(worldPos / cellSize));
    int2 nb = int2(floor(saturate(EncodeOctNormal(normal) * 0.5 + 0.5) * 3.99));
    uint lodBits = uint(lod);
    uint h1 = uint(cell.x) * 73856093u ^ uint(cell.y) * 19349663u ^ uint(cell.z) * 83492791u
        ^ (uint(nb.x + nb.y * 4) * 2654435761u) ^ (lodBits * 0x9E3779B9u);
    h1 ^= h1 >> 16; h1 *= 0x7FEB352Du; h1 ^= h1 >> 15;
    uint h2 = uint(cell.x) * 2971215073u ^ uint(cell.y) * 48063611u ^ uint(cell.z) * 1000000007u
        ^ (uint(nb.x * 7 + nb.y * 13 + 3) * 0x85EBCA6Bu) ^ (lodBits * 0xC2B2AE35u);
    h2 ^= h2 >> 16; h2 *= 0x846CA68Bu; h2 ^= h2 >> 16;
    slot = h1 & RadianceCacheMask;
    tag = (h2 == 0u) ? 1u : h2;
}

bool ProbeRadianceCacheRaw(float3 worldPos, float3 normal, float viewDist, out float3 outVal)
{
    outVal = float3(0.0, 0.0, 0.0);
    uint slot, tag;
    ComputeRadianceCacheKey(worldPos, normal, viewDist, slot, tag);
    uint4 entry = rtRadianceCache.Load4(slot * 16u);
    uint count = entry.z >> 16;
    uint age = rtExtraFlags.w - entry.w;
    if (entry.x != tag || count == 0u || ((rtExtraFlags.y & 2u) == 0u && age > 120u))
        return false;
    float3 cached = float3(
        f16tof32(entry.y & 0xFFFFu),
        f16tof32(entry.y >> 16),
        f16tof32(entry.z & 0xFFFFu));
    outVal = clamp(cached, 0.0, 32.0);
    return true;
}

// 切平面亚体素随机抖动查询：平行于命中表面抖动 ±0.425*cellSize 彻底抹平 0.35m 体素方格接缝，绝不穿墙漏光；未命中边缘自动回退中心槽。
float3 QueryRadianceCache(float3 worldPos, float3 normal, float viewDist, float uJitter)
{
    float3 camWorld = mul(rtWorldFromView, float4(0.0, 0.0, 0.0, 1.0)).xyz;
    float camDist = length(worldPos - camWorld);
    float lod = clamp(floor(log2(max(1.0, camDist * 0.15))), 0.0, 5.0);
    float cellSize = 0.35 * exp2(lod);
    float3 t, b;
    BuildOrthonormalBasis(normal, t, b);
    uint jh = asuint(uJitter) * 747796405u + 2891336453u;
    jh = ((jh >> ((jh >> 28u) + 4u)) ^ jh) * 277803737u;
    jh ^= (jh >> 22u);
    float2 j2 = float2(float(jh & 0xFFFFu), float(jh >> 16u)) * (1.0 / 65535.0) - 0.5;
    float3 jitteredPos = worldPos + (t * j2.x + b * j2.y) * (cellSize * 0.85);
    float3 val;
    if (ProbeRadianceCacheRaw(jitteredPos, normal, viewDist, val))
        return val;
    ProbeRadianceCacheRaw(worldPos, normal, viewDist, val);
    return val;
}

void UpdateRadianceCache(float3 worldPos, float3 normal, float viewDist, float3 newIrradiance)
{
    uint slot, tag;
    ComputeRadianceCacheKey(worldPos, normal, viewDist, slot, tag);
    uint4 oldEntry = rtRadianceCache.Load4(slot * 16u);
    float3 val = clamp(newIrradiance, 0.0, 32.0);
    uint newCount = 1u;
    if (oldEntry.x == tag)
    {
        uint oldCount = oldEntry.z >> 16;
        uint age = rtExtraFlags.w - oldEntry.w;
        float3 oldVal = clamp(float3(
            f16tof32(oldEntry.y & 0xFFFFu),
            f16tof32(oldEntry.y >> 16),
            f16tof32(oldEntry.z & 0xFFFFu)), 0.0, 32.0);
        float oldLum = dot(oldVal, float3(0.2126, 0.7152, 0.0722));
        float newLum = dot(val, float3(0.2126, 0.7152, 0.0722));
        float relDelta = abs(newLum - oldLum) / max(max(oldLum, newLum), 0.10);
        // 稳态保持 1/16 低噪平滑；开关灯或遮挡突变时自动提速 alpha->0.55 并回落计数消除多弹射 GI 余晖
        float transientBoost = smoothstep(0.45, 0.80, relDelta);
        float baseAlpha = (age > 12u || oldCount == 0u) ? 0.5 : max(0.08, 1.0 / float(min(oldCount + 1u, 16u)));
        float alpha = lerp(baseAlpha, 0.55, transientBoost);
        val = lerp(oldVal, val, alpha);
        newCount = (transientBoost > 0.5) ? 2u : min(oldCount + 1u, 255u);
    }
    uint rg16 = (f32tof16(val.x) & 0xFFFFu) | ((f32tof16(val.y) & 0xFFFFu) << 16);
    uint bCnt = (f32tof16(val.z) & 0xFFFFu) | (newCount << 16);
    rtRadianceCache.Store4(slot * 16u, uint4(tag, rg16, bCnt, rtExtraFlags.w));
}

[numthreads(256, 1, 1)]
void CSClearRadianceCache(uint3 dispatchId : SV_DispatchThreadID)
{
    uint idx = dispatchId.x;
    if (idx <= RadianceCacheMask)
        rtRadianceCache.Store4(idx * 16u, uint4(0u, 0u, 0u, 0u));
}

// 追踪主间接光线并在命中点估值：结合多弹射哈希辐射缓存 + RIS 单光源真实阴影抽样，并输出真实命中距离 outHitT 与命中法线 outHitNormal。
float4 EvaluateSceneRay(float3 origin, float3 rayDir, float maxDist, float fallbackMip,
    bool secondaryShadow, float uLight, bool allowCacheUpdate, out float outHitT, out float3 outHitNormal)
{
    outHitT = maxDist;
    outHitNormal = float3(0.0, 0.0, 0.0);
    RayDesc ray;
    ray.Origin = origin;
    ray.Direction = rayDir;
    ray.TMin = 0.004;
    ray.TMax = maxDist;

    RayQuery<RAY_FLAG_SKIP_PROCEDURAL_PRIMITIVES> q;
    q.TraceRayInline(sceneTlas, RAY_FLAG_NONE, 0x01u, ray);
    while (q.Proceed())
    {
        if (q.CandidateType() == CANDIDATE_NON_OPAQUE_TRIANGLE)
        {
            if (EvaluateCandidateAlphaMask(q.CandidateInstanceID(), q.CandidatePrimitiveIndex(), q.CandidateTriangleBarycentrics()))
                q.CommitNonOpaqueTriangleHit();
        }
    }

    if (q.CommittedStatus() != COMMITTED_TRIANGLE_HIT)
    {
        return float4(EvaluateEnvironmentOrSky(rayDir, fallbackMip), 0.0);
    }

    float hitT = q.CommittedRayT();
    outHitT = hitT;
    float3 hitWorldPos = origin + rayDir * hitT;
    uint instId = q.CommittedInstanceID();
    if (instId >= rtIndirectFlags.z)
    {
        outHitNormal = -rayDir;
        return float4(EvaluateEnvironmentOrSky(rayDir, fallbackMip), 1.0);
    }

    RTInstanceData inst = rtInstances[instId];
    float3 hitAlbedo = inst.baseColor.rgb;
    float3 hitNormal = -rayDir;
    float metal = saturate(inst.materialParams.x);
    float rough = clamp(inst.materialParams.y, 0.045, 1.0);
    float hitAo = 1.0;

    uint slot = inst.meshMeta.x;
    uint stride = inst.meshMeta.y;
    uint primIdx = q.CommittedPrimitiveIndex();
    if (slot < MaxUniqueRtMeshes && stride >= 32u && (primIdx * 3u + 2u) < inst.meshMeta.z)
    {
        uint i0 = rtMeshIndices[NonUniformResourceIndex(slot)].Load(primIdx * 3u + 0u);
        uint i1 = rtMeshIndices[NonUniformResourceIndex(slot)].Load(primIdx * 3u + 1u);
        uint i2 = rtMeshIndices[NonUniformResourceIndex(slot)].Load(primIdx * 3u + 2u);

        float2 bary = q.CommittedTriangleBarycentrics();
        float b0 = 1.0 - bary.x - bary.y;
        float b1 = bary.x;
        float b2 = bary.y;

        float3 n0 = asfloat(rtMeshVertices[NonUniformResourceIndex(slot)].Load3(i0 * stride + 12u));
        float3 n1 = asfloat(rtMeshVertices[NonUniformResourceIndex(slot)].Load3(i1 * stride + 12u));
        float3 n2 = asfloat(rtMeshVertices[NonUniformResourceIndex(slot)].Load3(i2 * stride + 12u));

        float3 localN = b0 * n0 + b1 * n1 + b2 * n2;
        float3 worldN = float3(
            dot(inst.normalRow0.xyz, localN),
            dot(inst.normalRow1.xyz, localN),
            dot(inst.normalRow2.xyz, localN));
        hitNormal = SafeUnit(worldN, -rayDir);
        if (dot(hitNormal, -rayDir) < 0.0)
            hitNormal = -hitNormal;

        if ((inst.meshMeta.w & 3u) != 0u)
        {
            float2 uv0 = asfloat(rtMeshVertices[NonUniformResourceIndex(slot)].Load2(i0 * stride + 24u));
            float2 uv1 = asfloat(rtMeshVertices[NonUniformResourceIndex(slot)].Load2(i1 * stride + 24u));
            float2 uv2 = asfloat(rtMeshVertices[NonUniformResourceIndex(slot)].Load2(i2 * stride + 24u));
            float2 hitUv = b0 * uv0 + b1 * uv1 + b2 * uv2;
            if ((inst.meshMeta.w & 1u) != 0u)
            {
                float3 sampledTex = rtMeshAlbedo[NonUniformResourceIndex(slot)].SampleLevel(linearWrapSampler, hitUv, 1.5).rgb;
                hitAlbedo *= sampledTex;
            }
            if ((inst.meshMeta.w & 2u) != 0u)
            {
                float3 orm = rtMeshMr[NonUniformResourceIndex(slot)].SampleLevel(linearWrapSampler, hitUv, 1.5).rgb;
                hitAo = lerp(1.0, saturate(orm.r), 0.85);
                rough = clamp(inst.materialParams.y * orm.g, 0.045, 1.0);
                metal = saturate(inst.materialParams.x * orm.b);
            }
        }
    }
    outHitNormal = hitNormal;

    if (inst.materialParams.z > 0.5)
    {
        return float4(min(max(hitAlbedo, 0.0), 64.0), 1.0);
    }

    float3 diffuseAlbedo = hitAlbedo * (1.0 - metal);
    float3 f0 = lerp(float3(0.04, 0.04, 0.04), hitAlbedo, metal);
    float3 cachedBounce = QueryRadianceCache(hitWorldPos, hitNormal, hitT, uLight);

    // 屏内命中优先复用完整多材质直接光着色，再叠加来自多弹射辐射缓存的二次漫反射能量。
    float2 screenUv;
    float hitViewZ;
    if (ProjectWorldToUv(hitWorldPos, screenUv, hitViewZ))
    {
        int2 sp = clamp(int2(screenUv * rtViewport.xy), int2(0, 0), int2(rtViewport.xy) - 1);
        float sd = sceneDepth.Load(int3(sp, 0));
        if (sd < 1.0)
        {
            float screenZ = -ViewPosAt(FullUv(sp), sd).z;
            float3 screenN = DecodeOctNormal(sceneNormal.Load(int3(sp, 0)));
            if (abs(screenZ - hitViewZ) < max(0.06, hitViewZ * 0.015) && dot(screenN, hitNormal) > 0.80)
            {
                float2 border = min(screenUv, 1.0 - screenUv);
                float screenWeight = saturate(min(border.x, border.y) * 16.0);
                if (screenWeight > 0.92)
                {
                    float3 screenHdr = min(max(sourceHdr.SampleLevel(linearClampSampler, screenUv, 0.0).rgb, 0.0), 32.0);
                    float3 combined = screenHdr + diffuseAlbedo * cachedBounce * 0.70;
                    return float4(min(combined, 64.0), 1.0);
                }
            }
        }
    }

    float3 radiance = diffuseAlbedo * (EvaluateEnvironmentOrSky(hitNormal, 0.85) * 0.45 + cachedBounce * 0.75) * hitAo;
    if (metal > 0.02)
    {
        float3 reflDir = reflect(rayDir, hitNormal);
        radiance += f0 * EvaluateEnvironmentOrSky(reflDir, rough) * (1.0 - rough * 0.5) * hitAo;
    }

    // RIS（重采样重要性采样）：在太阳 + 多态局部光缓冲（Point / Spot / Rectangle）中按未遮挡贡献权重随机抽样打真实阴影光线，根治局部光穿墙。
    float sumW = 0.0;
    float chosenW = 0.0;
    float3 chosenContrib = 0.0;
    float3 chosenDir = float3(0.0, 1.0, 0.0);
    float chosenDist = rtTracingParams.y;
    float r = frac(uLight);

    if (rtSunDirection.w > 0.5)
    {
        float ndl = saturate(dot(hitNormal, rtSunDirection.xyz));
        if (ndl > 0.0)
        {
            float3 vHit = -rayDir;
            float3 h = SafeUnit(vHit + rtSunDirection.xyz, hitNormal);
            float ndh = saturate(dot(hitNormal, h));
            float a2 = max(0.002, rough * rough * rough * rough);
            float denom = ndh * ndh * (a2 - 1.0) + 1.0;
            float dTerm = a2 / max(1e-5, Pi * denom * denom);
            float3 spec = f0 * min(dTerm * 0.25, 8.0);
            float3 c = (diffuseAlbedo * (1.0 / Pi) + spec) * rtSunRadiance.rgb * ndl;
            float w = max(1e-5, Luminance(c));
            sumW += w;
            chosenW = w;
            chosenContrib = c;
            chosenDir = rtSunDirection.xyz;
            chosenDist = rtTracingParams.y;
        }
    }

    uint polyLightCount = rtExtraFlags.y >> 16u;
    if (polyLightCount > 0u)
    {
        uint sampleCount = min(polyLightCount, 8u);
        float invProb = float(polyLightCount) / float(sampleCount);
        uint startSeed = uint(frac(uLight * 4099.0) * float(polyLightCount));
        [loop] for (uint sIdx = 0; sIdx < sampleCount; ++sIdx)
        {
            uint lIdx = (polyLightCount <= 8u) ? sIdx : ((startSeed + sIdx * 97u) % polyLightCount);
            RTPolymorphicLight pl = rtLights[lIdx];
            uint lType = uint(round(pl.radianceType.w));
            float3 lDir = float3(0.0, 1.0, 0.0);
            float dist = 1.0;
            float3 leAtten = 0.0;
            if (lType <= 1u)
            {
                float3 delta = pl.posRadius.xyz - hitWorldPos;
                float distSq = dot(delta, delta);
                float radius = max(0.05, pl.posRadius.w);
                if (distSq >= radius * radius) continue;
                dist = sqrt(max(distSq, 1e-6));
                lDir = delta / dist;
                float ratio = distSq / (radius * radius);
                float win = saturate(1.0 - ratio * ratio);
                float atten = (win * win) / max(distSq, 0.01);
                if (lType == 1u)
                {
                    float cosCone = dot(-lDir, pl.dirSoftRadius.xyz);
                    float spot = saturate((cosCone - pl.aux0.y) / max(1e-4, pl.aux0.x - pl.aux0.y));
                    atten *= spot * spot * (3.0 - 2.0 * spot);
                }
                leAtten = pl.radianceType.rgb * atten;
            }
            else
            {
                float3 hu = pl.dirSoftRadius.xyz;
                float3 hv = pl.aux0.xyz;
                float3 emitN = SafeUnit(cross(hu, hv), float3(0.0, 0.0, 1.0));
                if (dot(emitN, hitWorldPos - pl.posRadius.xyz) <= 0.0) continue;
                float3 delta = pl.posRadius.xyz - hitWorldPos;
                float distSq = max(dot(delta, delta), 0.01);
                dist = sqrt(distSq);
                lDir = delta / dist;
                float emitCos = saturate(dot(emitN, -lDir));
                leAtten = pl.radianceType.rgb * (pl.dirSoftRadius.w * emitCos / distSq);
            }
            float ndl = saturate(dot(hitNormal, lDir));
            if (ndl <= 0.0) continue;
            float3 c = diffuseAlbedo * (1.0 / Pi) * leAtten * (ndl * invProb);
            float w = Luminance(c);
            if (w > 1e-5)
            {
                sumW += w;
                r = frac(r * 1.6180339 + 0.3173);
                if (r * sumW < w)
                {
                    chosenW = w;
                    chosenContrib = c;
                    chosenDir = lDir;
                    chosenDist = max(0.02, dist - 0.02);
                }
            }
        }
    }
    else
    {
        [loop] for (uint pIdx = 0; pIdx < rtFlags.w; ++pIdx)
        {
            float3 delta = rtPointPosRange[pIdx].xyz - hitWorldPos;
            float distSq = dot(delta, delta);
            float radius = max(0.05, rtPointPosRange[pIdx].w);
            if (distSq < radius * radius)
            {
                float dist = sqrt(max(distSq, 1e-6));
                float3 lDir = delta / dist;
                float ndl = saturate(dot(hitNormal, lDir));
                if (ndl > 0.0)
                {
                    float ratio = distSq / (radius * radius);
                    float win = saturate(1.0 - ratio * ratio);
                    float atten = (win * win) / max(distSq, 0.01);
                    float3 c = diffuseAlbedo * (1.0 / Pi) * rtPointRadiance[pIdx].rgb * (atten * ndl);
                    float w = Luminance(c);
                    if (w > 1e-5)
                    {
                        sumW += w;
                        r = frac(r * 1.6180339 + 0.3173);
                        if (r * sumW < w)
                        {
                            chosenW = w;
                            chosenContrib = c;
                            chosenDir = lDir;
                            chosenDist = max(0.02, dist - 0.02);
                        }
                    }
                }
            }
        }

        [loop] for (uint lIdx = 0; lIdx < rtIndirectFlags.w; ++lIdx)
        {
            float3 delta = rtLocalPosRange[lIdx].xyz - hitWorldPos;
            float distSq = dot(delta, delta);
            float radius = max(0.05, rtLocalPosRange[lIdx].w);
            if (distSq < radius * radius)
            {
                float dist = sqrt(max(distSq, 1e-6));
                float3 lDir = delta / dist;
                float ndl = saturate(dot(hitNormal, lDir));
                if (ndl > 0.0)
                {
                    float ratio = distSq / (radius * radius);
                    float win = saturate(1.0 - ratio * ratio);
                    float atten = (win * win) / max(distSq, 0.01);
                    if (rtLocalRadiance[lIdx].w > 0.5)
                    {
                        float cosCone = dot(-lDir, rtLocalDirection[lIdx].xyz);
                        float innerCos = rtLocalDirection[lIdx].w;
                        float outerCos = rtLocalCone[lIdx].x;
                        float spot = saturate((cosCone - outerCos) / max(1e-4, innerCos - outerCos));
                        atten *= spot * spot;
                    }
                    float3 c = diffuseAlbedo * (1.0 / Pi) * rtLocalRadiance[lIdx].rgb * (atten * ndl);
                    float w = Luminance(c);
                    if (w > 1e-5)
                    {
                        sumW += w;
                        r = frac(r * 1.6180339 + 0.7131);
                        if (r * sumW < w)
                        {
                            chosenW = w;
                            chosenContrib = c;
                            chosenDir = lDir;
                            chosenDist = max(0.02, dist - 0.02);
                        }
                    }
                }
            }
        }
    }

    if (sumW > 1e-6 && chosenW > 1e-6)
    {
        float vis = 1.0;
        if (secondaryShadow)
        {
            vis = TraceAnyHitShadow(hitWorldPos + hitNormal * max(rtTracingParams.z, hitT * 0.002),
                                    chosenDir, chosenDist) ? 0.0 : 1.0;
        }
        if (vis > 0.0)
        {
            float risScale = min(sumW / chosenW, 16.0);
            radiance += chosenContrib * (risScale * vis);
        }
    }

    float3 clampedRad = min(max(radiance, 0.0), 64.0);
    return float4(clampedRad, 1.0);
}

// ============================================================================
// 阶段 1：双帧棋盘格全分辨率可见性硬件光追（方向光软阴影 + RTAO）与 R32_UINT 位压缩时域/SVGF
// ============================================================================

uint PackVisHist(float ao, float sh, float variance, float penumbra, float histLen)
{
    uint a9 = min(511u, uint(round(saturate(ao) * 511.0)));
    uint s9 = min(511u, uint(round(saturate(sh) * 511.0)));
    uint v5 = min(31u, uint(round(saturate(sqrt(max(0.0, variance))) * 31.0)));
    uint p5 = min(31u, uint(round(saturate(sqrt(max(0.0, penumbra))) * 31.0)));
    uint l4 = min(15u, uint(round(clamp(histLen, 0.0, 15.0))));
    return a9 | (s9 << 9u) | (v5 << 18u) | (p5 << 23u) | (l4 << 28u);
}

void UnpackVisHist(uint packed, out float ao, out float sh, out float variance, out float penumbra, out float histLen)
{
    ao = float(packed & 511u) * (1.0 / 511.0);
    sh = float((packed >> 9u) & 511u) * (1.0 / 511.0);
    float sv = float((packed >> 18u) & 31u) * (1.0 / 31.0);
    float sp = float((packed >> 23u) & 31u) * (1.0 / 31.0);
    variance = sv * sv;
    penumbra = sp * sp;
    histLen = float((packed >> 28u) & 15u);
}

uint PackVisGeom(float viewDist, float2 octN)
{
    uint z16 = (viewDist <= 0.0) ? 0u : max(1u, f32tof16(clamp(viewDist, 1e-3, 65000.0)) & 0xFFFFu);
    uint nx8 = min(255u, uint(round(saturate(octN.x * 0.5 + 0.5) * 255.0)));
    uint ny8 = min(255u, uint(round(saturate(octN.y * 0.5 + 0.5) * 255.0)));
    return z16 | (nx8 << 16u) | (ny8 << 24u);
}

void UnpackVisGeom(uint packed, out float viewDist, out float2 octN)
{
    uint z16 = packed & 0xFFFFu;
    viewDist = (z16 == 0u) ? -1.0 : f16tof32(z16);
    octN = float2(float((packed >> 16u) & 255u), float((packed >> 24u) & 255u)) * (2.0 / 255.0) - 1.0;
}

[numthreads(8, 8, 1)]
void CSTraceVisibility(uint3 dispatchId : SV_DispatchThreadID)
{
    int2 pixel = int2(dispatchId.xy);
    int2 extent = int2(rtPassParams.yz);
    if (any(pixel >= extent)) return;

    int2 fullPixel = VisToFullPixel(pixel, rtFlags.x);
    float depth = sceneDepth.Load(int3(fullPixel, 0));
    uint fbMode = uint(round(rtTemporalParams.w));
    float2 fallbackVis = float2(1.0, 1.0);
    if (fbMode != 0u)
    {
        float2 loadedFb = rtInputD.Load(int3(fullPixel, 0)).rg;
        if ((fbMode & 1u) != 0u) fallbackVis.x = loadedFb.x;
        if ((fbMode & 2u) != 0u) fallbackVis.y = loadedFb.y;
    }

    if (depth >= 1.0)
    {
        rtOutA[pixel] = float4(saturate(fallbackVis.x), saturate(fallbackVis.y), 0.0, 0.0);
        return;
    }

    float3 viewPos = ViewPosAt(FullUv(fullPixel), depth);
    float viewDist = max(1e-4, -viewPos.z);
    float3 worldPos = WorldPosFromView(viewPos);
    float3 worldNormal = DecodeOctNormal(sceneNormal.Load(int3(fullPixel, 0)));
    float3 rayOrigin = worldPos + worldNormal * max(rtTracingParams.z, viewDist * 0.0015);

    float ao = fallbackVis.x;
    if (rtFlags.z != 0u)
    {
        float2 uAo = SampleSequence2D(uint2(pixel), rtFlags.x, 0u);
        float3 aoDir = SampleCosineHemisphere(uAo, worldNormal);
        RayDesc aoRay;
        aoRay.Origin = rayOrigin;
        aoRay.Direction = aoDir;
        aoRay.TMin = 0.002;
        aoRay.TMax = rtTracingParams.x;

        RayQuery<RAY_FLAG_ACCEPT_FIRST_HIT_AND_END_SEARCH | RAY_FLAG_SKIP_PROCEDURAL_PRIMITIVES> qAo;
        qAo.TraceRayInline(sceneTlas, RAY_FLAG_NONE, 0x01u, aoRay);
        while (qAo.Proceed())
        {
            if (qAo.CandidateType() == CANDIDATE_NON_OPAQUE_TRIANGLE)
            {
                if (EvaluateCandidateAlphaMask(qAo.CandidateInstanceID(), qAo.CandidatePrimitiveIndex(), qAo.CandidateTriangleBarycentrics()))
                    qAo.CommitNonOpaqueTriangleHit();
            }
        }
        if (qAo.CommittedStatus() == COMMITTED_TRIANGLE_HIT)
        {
            float hitRatio = saturate(qAo.CommittedRayT() / max(1e-3, rtTracingParams.x));
            ao = lerp(1.0, hitRatio, saturate(rtStrengths.y));
        }
        else
        {
            ao = 1.0;
        }
    }

    float shadow = fallbackVis.y;
    float penumbra = 0.0;
    if (rtFlags.y != 0u && rtSunDirection.w > 0.5)
    {
        float ndl = dot(worldNormal, rtSunDirection.xyz);
        if (ndl <= 0.0)
        {
            shadow = 0.0;
        }
        else
        {
            float2 uSun = SampleSequence2D(uint2(pixel), rtFlags.x, 1u);
            float diskRadius = tan(clamp(rtSunRadiance.w, 0.0, 0.15));
            float r = sqrt(uSun.x) * diskRadius;
            float phi = 2.0 * Pi * uSun.y;
            float3 sunT, sunB;
            BuildOrthonormalBasis(rtSunDirection.xyz, sunT, sunB);
            float3 shadowDir = SafeUnit(rtSunDirection.xyz + sunT * (r * cos(phi)) + sunB * (r * sin(phi)), rtSunDirection.xyz);
            if (dot(shadowDir, worldNormal) <= 0.001)
                shadowDir = rtSunDirection.xyz;

            RayDesc shRay;
            shRay.Origin = rayOrigin;
            shRay.Direction = shadowDir;
            shRay.TMin = 0.002;
            shRay.TMax = rtTracingParams.y;

            RayQuery<RAY_FLAG_ACCEPT_FIRST_HIT_AND_END_SEARCH | RAY_FLAG_SKIP_PROCEDURAL_PRIMITIVES> qSh;
            qSh.TraceRayInline(sceneTlas, RAY_FLAG_NONE, 0x02u, shRay);
            while (qSh.Proceed())
            {
                if (qSh.CandidateType() == CANDIDATE_NON_OPAQUE_TRIANGLE)
                {
                    if (EvaluateCandidateAlphaMask(qSh.CandidateInstanceID(), qSh.CandidatePrimitiveIndex(), qSh.CandidateTriangleBarycentrics()))
                        qSh.CommitNonOpaqueTriangleHit();
                }
            }
            if (qSh.CommittedStatus() == COMMITTED_TRIANGLE_HIT)
            {
                shadow = 0.0;
                float projY = abs(rtClipFromView[1][1]);
                penumbra = saturate((qSh.CommittedRayT() * diskRadius * 0.5 * projY) / max(viewDist, 0.15) * 8.0);
            }
            else
            {
                shadow = 1.0;
            }
        }
    }

    rtOutA[pixel] = float4(saturate(ao), saturate(shadow), sqrt(saturate(penumbra)), 1.0);
}

float FastLinearViewZ(float depth)
{
    float vz = rtViewFromClip[2][2] * depth + rtViewFromClip[2][3];
    float vw = rtViewFromClip[3][2] * depth + rtViewFromClip[3][3];
    return max(1e-3, -(vz / (abs(vw) > 1e-8 ? vw : 1e-8)));
}

groupshared float4 gsTempVisRaw[180]; // 18x10 共享瓦片 (ao, sh, sqrtPen, viewDist)，3x3 方差盒零额外全局读（2.8 KiB -> 100% 占空比）

[numthreads(16, 8, 1)]
void CSTemporalVisibility(uint3 groupId : SV_GroupID, uint3 localId : SV_GroupThreadID,
                          uint3 dispatchId : SV_DispatchThreadID, uint tid : SV_GroupIndex)
{
    int2 extent = int2(rtPassParams.yz);
    int2 basePx = int2(groupId.x * 16u, groupId.y * 8u) - 1;
    for (uint idx = tid; idx < 180u; idx += 128u)
    {
        uint lyU = (idx * 3641u) >> 16u; // 精确 idx / 18 (0..179)
        uint lxU = idx - lyU * 18u;
        int2 q = clamp(basePx + int2(int(lxU), int(lyU)), int2(0, 0), extent - 1);
        float4 rawV = rtInputA.Load(int3(q, 0));
        float qZ = -1.0;
        if (rawV.w >= 0.5)
        {
            int2 qFull = VisToFullPixel(q, rtFlags.x);
            float qD = sceneDepth.Load(int3(qFull, 0));
            if (qD < 1.0) qZ = FastLinearViewZ(qD);
        }
        gsTempVisRaw[idx] = float4(rawV.x, rawV.y, rawV.z, qZ);
    }
    GroupMemoryBarrierWithGroupSync();

    int2 pixel = int2(dispatchId.xy);
    if (any(pixel >= extent)) return;

    int lx = int(localId.x) + 1;
    int ly = int(localId.y) + 1;
    float4 cTile = gsTempVisRaw[ly * 18 + lx];
    float viewDist = cTile.w;
    if (viewDist <= 0.0)
    {
        rtOutU0[pixel] = PackVisHist(cTile.x, cTile.y, 0.0, 0.0, 0.0);
        rtOutU1[pixel] = 0u;
        return;
    }

    int2 fullPixel = VisToFullPixel(pixel, rtFlags.x);
    float2 currOctN = sceneNormal.Load(int3(fullPixel, 0));
    float3 currN = DecodeOctNormal(currOctN);

    float2 currVis = cTile.xy;
    float maxPenumbra = cTile.z * cTile.z;
    float2 m1 = currVis;
    float2 m2 = currVis * currVis;
    float wBoxSum = 1.0;
    float depthBoxTol = max(0.06, viewDist * 0.04);

    [unroll] for (int dy = -1; dy <= 1; ++dy)
    {
        [unroll] for (int dx = -1; dx <= 1; ++dx)
        {
            if (dx == 0 && dy == 0) continue;
            float4 s = gsTempVisRaw[(ly + dy) * 18 + (lx + dx)];
            if (s.w <= 0.0 || abs(s.w - viewDist) > depthBoxTol) continue;
            m1 += s.xy;
            m2 += s.xy * s.xy;
            maxPenumbra = max(maxPenumbra, s.z * s.z);
            wBoxSum += 1.0;
        }
    }
    m1 /= wBoxSum;
    m2 /= wBoxSum;
    float2 sigma = sqrt(max(0.0, m2 - m1 * m1));
    float2 clampMin = saturate(m1 - 1.5 * sigma - 0.02);
    float2 clampMax = saturate(m1 + 1.5 * sigma + 0.02);

    float2 accum = currVis;
    float histLen = 1.0;
    float combinedVar = max(sigma.x * sigma.x, sigma.y * sigma.y);

    if ((uint(round(rtTemporalParams.y)) & 1u) != 0u)
    {
        float2 currUv = FullUv(fullPixel);
        float2 objVel = sceneVelocity.Load(int3(fullPixel, 0));
        bool hasObjVel = all(abs(objVel) <= 1.5);
        bool stationary = hasObjVel && all(abs(objVel) < 1e-6);
        float2 prevUv = currUv;
        float objectMotion = 0.0;
        bool camUvOk = stationary;
        if (!stationary)
        {
            float depth = sceneDepth.Load(int3(fullPixel, 0));
            float3 viewPos = ViewPosAt(currUv, depth);
            float3 worldPos = WorldPosFromView(viewPos);
            float4 prevClip = mul(rtPreviousClipFromWorld, float4(worldPos, 1.0));
            camUvOk = (prevClip.w > 1e-6);
            float2 camPrevUv = camUvOk ? (prevClip.xy / prevClip.w * float2(0.5, -0.5) + 0.5) : currUv;
            prevUv = hasObjVel ? (currUv + objVel) : camPrevUv;
            objectMotion = (hasObjVel && camUvOk) ? length(prevUv - camPrevUv) : 0.0;
        }
        if (hasObjVel || camUvOk)
        {
            if (all(prevUv >= 0.0) && all(prevUv < 1.0))
            {
                int visScaleI = max(1, int(rtExtraFlags.z));
                int2 prevSub = VisSubOffset(visScaleI, rtFlags.x - 1u);
                float2 prevSubOff = (visScaleI > 1) ? ((float2(prevSub) + 0.5) / float(visScaleI)) : float2(0.5, 0.5);
                float2 prevTexel = prevUv * float2(extent) - prevSubOff;
                int2 baseTc = int2(floor(prevTexel));
                float2 f = frac(prevTexel);
                float2 histSum = 0.0;
                float lenSum = 0.0, varSum = 0.0, wSum = 0.0, penHistMax = 0.0;
                float depthTol = max(0.05, viewDist * (0.05 + min(0.35, objectMotion * 4.0)));

                [unroll] for (int oy = 0; oy <= 1; ++oy)
                {
                    [unroll] for (int ox = 0; ox <= 1; ++ox)
                    {
                        float bw = (ox == 0 ? 1.0 - f.x : f.x) * (oy == 0 ? 1.0 - f.y : f.y);
                        if (bw < 1e-4) continue; // 静止相机零权重剪枝：4 次历史访存直降为 1 次！
                        int2 tc = clamp(baseTc + int2(ox, oy), int2(0, 0), extent - 1);
                        float pZ;
                        float2 pOctN;
                        UnpackVisGeom(rtInputU1.Load(int3(tc, 0)), pZ, pOctN);
                        if (pZ <= 0.0 || abs(pZ - viewDist) > depthTol) continue;
                        float3 prevN = DecodeOctNormal(pOctN);
                        if (dot(currN, prevN) < 0.85) continue;
                        float pAo, pSh, pVar, pPen, pLen;
                        UnpackVisHist(rtInputU0.Load(int3(tc, 0)), pAo, pSh, pVar, pPen, pLen);
                        if (pLen < 0.5) continue;
                        histSum += float2(pAo, pSh) * bw;
                        lenSum += pLen * bw;
                        varSum += pVar * bw;
                        penHistMax = max(penHistMax, pPen);
                        wSum += bw;
                    }
                }
                if (wSum > 0.05)
                {
                    float2 prevVis = clamp(histSum / wSum, clampMin, clampMax);
                    histLen = min(15.0, (lenSum / wSum) + 1.0);
                    float alpha = max(1.0 / histLen, 1.0 - clamp(rtTemporalParams.x, 0.0, 0.93));
                    accum = lerp(prevVis, currVis, alpha);
                    float2 diff = currVis - accum;
                    combinedVar = lerp(varSum / wSum, max(diff.x * diff.x, diff.y * diff.y), max(alpha, 0.15));
                    if (accum.y < 0.992 || sigma.y > 0.015)
                        maxPenumbra = max(maxPenumbra, penHistMax * 0.92);
                }
            }
        }
    }

    rtOutU0[pixel] = PackVisHist(accum.x, accum.y, combinedVar, maxPenumbra, histLen);
    rtOutU1[pixel] = PackVisGeom(viewDist, currOctN);
}

void WriteVisFinal(int2 pixel, float2 vis, uint visScale)
{
    int2 fullExtent = int2(rtViewport.xy);
    float aoOut = saturate(vis.x);
    float shOut = rtFlags.y != 0u ? saturate(lerp(1.0, vis.y, saturate(rtStrengths.x))) : saturate(vis.y);
    float2 outVal = float2(aoOut, shOut);
    if (visScale <= 1u)
    {
        if (all(pixel < fullExtent))
            rtVisibilityOut[pixel] = outVal;
        return;
    }
    int scaleI = int(visScale);
    [loop] for (uint sy = 0u; sy < visScale; ++sy)
        [loop] for (uint sx = 0u; sx < visScale; ++sx)
        {
            int2 dst = pixel * scaleI + int2(int(sx), int(sy));
            if (all(dst < fullExtent))
                rtVisibilityOut[dst] = outVal;
        }
}

[numthreads(8, 8, 1)]
void CSATrousVisibility(uint3 dispatchId : SV_DispatchThreadID)
{
    int2 pixel = int2(dispatchId.xy);
    int2 extent = int2(rtPassParams.yz);
    if (any(pixel >= extent)) return;

    uint centerPacked = rtInputU0.Load(int3(pixel, 0));
    float cAo, cSh, variance, penumbra, histLen;
    UnpackVisHist(centerPacked, cAo, cSh, variance, penumbra, histLen);
    float centerZ;
    float2 centerOctN;
    UnpackVisGeom(rtInputU1.Load(int3(pixel, 0)), centerZ, centerOctN);
    uint visScale = max(1u, rtExtraFlags.z);

    if (centerZ <= 0.0)
    {
        if (rtPassParams.w < 2u)
            rtOutU0[pixel] = centerPacked;
        else
            WriteVisFinal(pixel, float2(cAo, cSh), visScale);
        return;
    }

    float3 centerN = DecodeOctNormal(centerOctN);
    variance = max(1e-5, variance);
    histLen = max(1.0, histLen);

    int stepSize = max(1, int(rtPassParams.x));
    float kernelScale = (penumbra < 0.02 && histLen > 6.0 && rtFlags.z == 0u) ? 0.0 : 1.0;
    float2 centerVis = float2(cAo, cSh);
    float2 sum = centerVis * ((6.0 / 16.0) * (6.0 / 16.0));
    float wSum = (6.0 / 16.0) * (6.0 / 16.0);

    if (kernelScale > 0.0)
    {
        float sigmaZ = max(0.02, centerZ * 0.01 * float(stepSize));
        float sigmaV = max(0.08, (2.5 + 3.0 * penumbra) * sqrt(variance) + (histLen < 4.0 ? 0.25 : 0.0));
        const float kw[5] = { 1.0 / 16.0, 4.0 / 16.0, 6.0 / 16.0, 4.0 / 16.0, 1.0 / 16.0 };

        [unroll] for (int oy = -2; oy <= 2; ++oy)
        {
            [unroll] for (int ox = -2; ox <= 2; ++ox)
            {
                if (ox == 0 && oy == 0) continue;
                int2 q = pixel + int2(ox, oy) * stepSize;
                if (any(q < 0) || any(q >= extent)) continue;

                float qZ;
                float2 qOctN;
                UnpackVisGeom(rtInputU1.Load(int3(q, 0)), qZ, qOctN);
                if (qZ <= 0.0) continue;
                float3 qN = DecodeOctNormal(qOctN);
                float cosN = saturate(dot(centerN, qN));
                if (cosN < 0.75) continue;

                float qAo, qSh, qVar, qPen, qLen;
                UnpackVisHist(rtInputU0.Load(int3(q, 0)), qAo, qSh, qVar, qPen, qLen);

                float c2 = cosN * cosN;
                float c4 = c2 * c2;
                float c8 = c4 * c4;
                float c16 = c8 * c8;
                float wN = c16 * c16;
                float dz = abs(qZ - centerZ) / sigmaZ;
                float wZ = exp2(-0.72134752 * dz * dz);
                float dv = max(abs(qAo - cAo), abs(qSh - cSh) / max(0.25, 0.25 + penumbra));
                float wV = exp2(-1.44269504 * (dv / sigmaV));
                float w = kw[ox + 2] * kw[oy + 2] * wN * wZ * wV;
                sum += float2(qAo, qSh) * w;
                wSum += w;
            }
        }
    }

    float2 filtered = sum / max(1e-6, wSum);
    if (rtPassParams.w < 2u)
        rtOutU0[pixel] = PackVisHist(filtered.x, filtered.y, variance, penumbra, histLen);
    else
        WriteVisFinal(pixel, filtered, visScale);
}

// ============================================================================
// 阶段 2：半分辨率硬件光追反射 (VNDF) 与全局漫反射间接光 (RTGI) + SVGF 降噪
// ============================================================================

float3 ReconstructSpecRayDir(int2 halfPixel, uint frameIdx, float3 viewDir, float3 worldNormal, float rough)
{
    if (rough < 0.06) return reflect(-viewDir, worldNormal);
    float3 t, b;
    BuildOrthonormalBasis(worldNormal, t, b);
    float3 vLocal = float3(dot(viewDir, t), dot(viewDir, b), max(1e-4, dot(viewDir, worldNormal)));
    float2 uSpec = SampleSequence2D(uint2(halfPixel), frameIdx, 2u);
    float3 hLocal = SampleGgxVndf(vLocal, rough * rough, uSpec);
    float3 hWorld = SafeUnit(t * hLocal.x + b * hLocal.y + worldNormal * hLocal.z, worldNormal);
    float3 reflDir = reflect(-viewDir, hWorld);
    return (dot(reflDir, worldNormal) <= 0.005) ? reflect(-viewDir, worldNormal) : reflDir;
}

float EvalGgxVndfPdf(float3 V, float3 N, float alpha, float3 L)
{
    float ndv = dot(N, V);
    float ndl = dot(N, L);
    if (ndv <= 1e-4 || ndl <= 1e-4) return 0.0;
    float3 H = SafeUnit(V + L, N);
    float ndh = saturate(dot(N, H));
    float a2 = max(1e-5, alpha * alpha);
    float denom = ndh * ndh * (a2 - 1.0) + 1.0;
    float D = a2 / max(1e-8, Pi * denom * denom);
    float gDenom = ndv + sqrt(a2 + (1.0 - a2) * ndv * ndv);
    return D / max(1e-6, 2.0 * gDenom);
}

[numthreads(8, 8, 1)]
void CSTraceIndirect(uint3 dispatchId : SV_DispatchThreadID)
{
    int2 halfPixel = int2(dispatchId.xy);
    int2 extent = int2(rtPassParams.yz);
    if (any(halfPixel >= extent)) return;

    int2 fullPixel = HalfToFullPixel(halfPixel, rtFlags.x);
    float depth = sceneDepth.Load(int3(fullPixel, 0));
    if (depth >= 1.0)
    {
        rtOutA[halfPixel] = 0.0;
        rtOutB[halfPixel] = 0.0;
        rtOutC[halfPixel] = 0.0;
        rtVisibilityOut[halfPixel] = float2(rtTracingParams.y, rtTracingParams.y);
        return;
    }

    float rough;
    if (!UnpackSceneRoughness(sceneMaterial.Load(int3(fullPixel, 0)).a, rough))
    {
        rtOutA[halfPixel] = 0.0;
        rtOutB[halfPixel] = 0.0;
        rtOutC[halfPixel] = 0.0;
        rtVisibilityOut[halfPixel] = float2(rtTracingParams.y, rtTracingParams.y);
        return;
    }

    float3 viewPos = ViewPosAt(FullUv(fullPixel), depth);
    float viewDist = max(1e-4, -viewPos.z);
    float3 worldPos = WorldPosFromView(viewPos);
    float3 worldNormal = DecodeOctNormal(sceneNormal.Load(int3(fullPixel, 0)));
    float3 cameraWorld = mul(rtWorldFromView, float4(0.0, 0.0, 0.0, 1.0)).xyz;
    float3 viewDir = SafeUnit(cameraWorld - worldPos, worldNormal);
    float3 rayOrigin = worldPos + worldNormal * max(rtTracingParams.z, viewDist * 0.0015);

    bool sparseUpdate = ((uint(halfPixel.x) & 1u) == (rtFlags.x & 1u))
        && ((uint(halfPixel.y) & 1u) == ((rtFlags.x >> 1u) & 1u));
    float2 uRis = SampleSequence2D(uint2(halfPixel), rtFlags.x, 4u);

    float specHitT = rtTracingParams.y;
    float4 specOut = float4(0.0, 0.0, 0.0, -1.0);
    float2 specHitOct = float2(2.0, 2.0); // > 1.5 哨兵表示未命中几何（天空/无效）
    if (rtIndirectFlags.x != 0u && rough <= rtTracingParams.w)
    {
        float3 reflDir = ReconstructSpecRayDir(halfPixel, rtFlags.x, viewDir, worldNormal, rough);
        float3 specHitN = 0.0;
        float4 tracedSpec = EvaluateSceneRay(rayOrigin, reflDir, rtTracingParams.y, rough, true, uRis.x, false, specHitT, specHitN);
        float3 envBase = rtSkyZenith.w > 0.0 ? EvaluateEnvironmentOrSky(reflDir, rough) : float3(0.0, 0.0, 0.0);
        float3 specDeltaOrRad = rtSkyZenith.w > 0.0
            ? (tracedSpec.w > 0.5 ? max(tracedSpec.rgb - envBase, -envBase) : float3(0.0, 0.0, 0.0))
            : tracedSpec.rgb;
        specOut = float4(clamp(specDeltaOrRad, -32.0, 64.0), viewDist);
        if (tracedSpec.w > 0.5)
            specHitOct = EncodeOctNormal(specHitN);
    }
    else
    {
        specOut = float4(0.0, 0.0, 0.0, viewDist);
    }

    float giHitT = rtTracingParams.y * 0.5;
    float4 giOut = float4(0.0, 0.0, 0.0, viewDist);
    float2 giHitOct = float2(2.0, 2.0); // > 1.5 哨兵表示未命中有效几何（天空）
    if (rtIndirectFlags.y != 0u)
    {
        float2 uGi = SampleSequence2D(uint2(halfPixel), rtFlags.x, 3u);
        float3 giDir = SampleCosineHemisphere(uGi, worldNormal);
        float3 giHitN = 0.0;
        float4 tracedGi = EvaluateSceneRay(rayOrigin, giDir, rtTracingParams.y * 0.5, 0.75, true, uRis.y, false, giHitT, giHitN);
        // 仅当命中附近表面时计入额外反弹漫反射，避免与已有天空/IBL 环境漫反射重复叠加。
        float3 bounceIrradiance = tracedGi.w > 0.5 ? tracedGi.rgb : float3(0.0, 0.0, 0.0);
        // 将主表面真实入射间接辐照度写入世界空间缓存（供下一弹命中该表面时读取，杜绝单墙自身直接光 4x 自激回声）。
        if (sparseUpdate && (rtExtraFlags.y & 2u) == 0u)
            UpdateRadianceCache(worldPos, worldNormal, viewDist, bounceIrradiance);
        giOut = float4(min(max(bounceIrradiance, 0.0), 32.0), viewDist);
        if (tracedGi.w > 0.5)
            giHitOct = EncodeOctNormal(giHitN);
    }

    rtOutA[halfPixel] = specOut;
    rtOutB[halfPixel] = giOut;
    rtOutC[halfPixel] = PackHitNorm4(giHitOct, specHitOct);
    rtVisibilityOut[halfPixel] = float2(specHitT, giHitT);
}

// ============================================================================
// 升级 ②：单帧无偏 Pairwise-MIS 4 邻域空间 ReSTIR GI 复用（零历史拖尾、严格能量守恒）
// ============================================================================
float EvaluateGiGeometryFactor(float3 origin, float3 normal, float3 hitPos, float3 hitNormal, out float3 outDir, out float outDist)
{
    float3 v = hitPos - origin;
    float d2 = dot(v, v);
    if (d2 < 1e-4)
    {
        outDir = normal;
        outDist = 0.0;
        return 0.0;
    }
    float invD = rsqrt(d2);
    outDir = v * invD;
    outDist = d2 * invD;
    float cosS = dot(normal, outDir);
    float cosH = dot(hitNormal, -outDir);
    if (cosS <= 0.002 || cosH <= 0.002) return 0.0;
    return (cosS * cosH) / max(d2, 1e-4);
}

[numthreads(8, 8, 1)]
void CSReuseIndirectGI(uint3 dispatchId : SV_DispatchThreadID)
{
    int2 halfPixel = int2(dispatchId.xy);
    int2 extent = int2(rtPassParams.yz);
    if (any(halfPixel >= extent)) return;

    uint reuseMask = rtPassParams.w;
    bool doGi = (reuseMask & 1u) != 0u;
    bool doSpec = (reuseMask & 2u) != 0u;

    float4 selfSpec = rtInputA.Load(int3(halfPixel, 0));
    float zI = selfSpec.w;
    if (zI <= 0.0)
    {
        if (doGi) rtOutA[halfPixel] = 0.0;
        if (doSpec) rtOutB[halfPixel] = 0.0;
        return;
    }

    float3 selfGi = rtInputB.Load(int3(halfPixel, 0)).rgb;
    float4 selfRes = UnpackHitNorm4(rtInputC.Load(int3(halfPixel, 0)));
    float2 selfHit2 = rtInputRgA.Load(int3(halfPixel, 0));
    float selfSpecHitT = selfHit2.x;
    float selfHitT = selfHit2.y;
    float selfLum = Luminance(selfGi);

    int2 fullPxI = HalfToFullPixel(halfPixel, rtFlags.x);
    float dI = sceneDepth.Load(int3(fullPxI, 0));
    if (dI >= 1.0)
    {
        if (doGi) rtOutA[halfPixel] = float4(selfGi, 0.0);
        if (doSpec) rtOutB[halfPixel] = selfSpec;
        return;
    }
    float3 xI = WorldPosFromView(ViewPosAt(FullUv(fullPxI), dI));
    float3 nI = DecodeOctNormal(sceneNormal.Load(int3(fullPxI, 0)));
    float3 oI = xI + nI * max(rtTracingParams.z, zI * 0.0015);

    float2 uRot = SampleSequence2D(uint2(halfPixel), rtFlags.x, 5u);
    float2 uPick = SampleSequence2D(uint2(halfPixel), rtFlags.x, 6u);
    float theta0 = uRot.x * (2.0 * Pi);
    float radJitter = 0.78 + 0.36 * uRot.y;

    // 1) 无偏 Pairwise-MIS 4 邻域空间 ReSTIR GI 复用 -> rtOutA (giReused)
    if (doGi)
    {
        bool hasSelfHit = (selfRes.x <= 1.5 && selfHitT > 0.004 && selfLum > 1e-6);
        float3 selfDir = hasSelfHit ? SampleCosineHemisphere(SampleSequence2D(uint2(halfPixel), rtFlags.x, 3u), nI) : nI;
        float3 selfHitN = hasSelfHit ? DecodeOctNormal(selfRes.xy) : -nI;
        float3 selfHitPos = oI + selfDir * selfHitT;
        float gSelfAtI = hasSelfHit
            ? ((saturate(dot(nI, selfDir)) * saturate(dot(selfHitN, -selfDir))) / max(selfHitT * selfHitT, 1e-4))
            : 0.0;

        float rng = uPick.x;
        static const float Radii[4] = { 2.5, 4.5, 6.5, 8.5 };
        int validNeighbors = 0;
        float mcSum = 0.0;
        float nbrRawWSum = 0.0;

        float3 chosenGi = 0.0;
        float chosenLum = 0.0;
        float3 chosenHitPos = 0.0;
        float3 chosenHitN = nI;
        float chosenHitT = 0.0;

        [unroll] for (int k = 0; k < 4; ++k)
        {
            float ang = theta0 + float(k) * (Pi * 0.5 + 0.37);
            float r = Radii[k] * radJitter;
            int2 q = halfPixel + int2(round(float2(cos(ang), sin(ang)) * r));
            if (any(q < 0) || any(q >= extent) || all(q == halfPixel)) continue;

            float zJ = rtInputA.Load(int3(q, 0)).w;
            if (zJ <= 0.0) continue;
            float depthTol = max(0.06, min(zI, zJ) * 0.05);
            if (abs(zJ - zI) > depthTol) continue;

            int2 fullPxJ = HalfToFullPixel(q, rtFlags.x);
            float dJ = sceneDepth.Load(int3(fullPxJ, 0));
            if (dJ >= 1.0) continue;
            float3 nJ = DecodeOctNormal(sceneNormal.Load(int3(fullPxJ, 0)));
            if (dot(nI, nJ) < 0.80) continue;

            float3 xJ = WorldPosFromView(ViewPosAt(FullUv(fullPxJ), dJ));
            float3 oJ = xJ + nJ * max(rtTracingParams.z, zJ * 0.0015);
            validNeighbors += 1;

            if (hasSelfHit && gSelfAtI > 1e-10)
            {
                float3 tmpDir;
                float tmpDist;
                float gSelfAtJ = EvaluateGiGeometryFactor(oJ, nJ, selfHitPos, selfHitN, tmpDir, tmpDist);
                mcSum += gSelfAtI / max(gSelfAtI + gSelfAtJ, 1e-12);
            }

            float4 resJ = UnpackHitNorm4(rtInputC.Load(int3(q, 0)));
            if (resJ.x > 1.5) continue;
            float3 giJ = rtInputB.Load(int3(q, 0)).rgb;
            float lumJ = Luminance(giJ);
            if (lumJ <= 1e-6) continue;
            float hitTJ = rtInputRgA.Load(int3(q, 0)).y;
            if (hitTJ <= 0.004) continue;

            float3 dirJ = SampleCosineHemisphere(SampleSequence2D(uint2(q), rtFlags.x, 3u), nJ);
            float3 hitNJ = DecodeOctNormal(resJ.xy);
            float3 hitPosJ = oJ + dirJ * hitTJ;
            float gJAtJ = (saturate(dot(nJ, dirJ)) * saturate(dot(hitNJ, -dirJ))) / max(hitTJ * hitTJ, 1e-4);
            if (gJAtJ <= 1e-10) continue;

            float3 dirItoJ;
            float distItoJ;
            float gJAtI = EvaluateGiGeometryFactor(oI, nI, hitPosJ, hitNJ, dirItoJ, distItoJ);
            if (gJAtI <= 1e-10) continue;

            float wJ = lumJ * (gJAtI / max(gJAtJ + gJAtI, 1e-12));
            nbrRawWSum += wJ;
            rng = frac(rng * 1.6180339 + 0.3173);
            if (rng * nbrRawWSum < wJ)
            {
                chosenGi = giJ;
                chosenLum = lumJ;
                chosenHitPos = hitPosJ;
                chosenHitN = hitNJ;
                chosenHitT = hitTJ;
            }
        }

        if (validNeighbors == 0)
        {
            rtOutA[halfPixel] = float4(selfGi, 0.0);
        }
        else
        {
            float invK = 1.0 / float(validNeighbors);
            float wSelf = hasSelfHit ? ((mcSum * invK) * selfLum) : 0.0;
            float wNbr = nbrRawWSum * invK;
            float wTotal = wSelf + wNbr;
            if (wTotal <= 1e-7)
            {
                rtOutA[halfPixel] = 0.0;
            }
            else if (uPick.y * wTotal < wSelf)
            {
                float3 outGi = min(selfGi * (wTotal / max(selfLum, 1e-7)), 32.0);
                rtOutA[halfPixel] = float4(outGi, 0.0);
            }
            else
            {
                float3 safeTarget = chosenHitPos + chosenHitN * max(0.008, chosenHitT * 0.0025);
                float3 toTarget = safeTarget - oI;
                float distSq = dot(toTarget, toTarget);
                if (distSq <= 1e-4)
                {
                    rtOutA[halfPixel] = 0.0;
                }
                else
                {
                    float dist = sqrt(distSq);
                    float3 shadowDir = toTarget / dist;
                    float maxT = max(0.004, dist * 0.992 - 0.005);
                    if (TraceAnyHitShadow(oI, shadowDir, maxT))
                        rtOutA[halfPixel] = 0.0;
                    else
                        rtOutA[halfPixel] = float4(min(chosenGi * (wTotal / max(chosenLum, 1e-7)), 32.0), 0.0);
                }
            }
        }
    }

    // 2) 满配方案 B：4 邻域自归一化 Pairwise-MIS GGX 镜面空间复用（三维视差重连 + 可见性防漏光）-> rtOutB (specReused)
    if (doSpec)
    {
        float roughI;
        bool litI = UnpackSceneRoughness(sceneMaterial.Load(int3(fullPxI, 0)).a, roughI);
        if (rtIndirectFlags.x == 0u || !litI || roughI < 0.065 || roughI > rtTracingParams.w)
        {
            rtOutB[halfPixel] = selfSpec;
            return;
        }

        float3 cameraWorld = mul(rtWorldFromView, float4(0.0, 0.0, 0.0, 1.0)).xyz;
        float3 vI = SafeUnit(cameraWorld - xI, nI);
        float alphaI = roughI * roughI;
        float3 selfSpecDir = ReconstructSpecRayDir(halfPixel, rtFlags.x, vI, nI, roughI);
        bool hasSelfSpecHit = (selfRes.z <= 1.5 && selfSpecHitT > 0.004);
        float3 selfSpecHitN = hasSelfSpecHit ? DecodeOctNormal(selfRes.zw) : -selfSpecDir;
        float3 selfSpecHitPos = oI + selfSpecDir * selfSpecHitT;
        float pSelfSaI = EvalGgxVndfPdf(vI, nI, alphaI, selfSpecDir);
        float pSelfAreaI = hasSelfSpecHit
            ? (pSelfSaI * saturate(dot(selfSpecHitN, -selfSpecDir)) / max(selfSpecHitT * selfSpecHitT, 1e-4))
            : pSelfSaI;

        static const float SpecRingMul[2] = { 0.65, 1.25 };
        float baseSpecR = clamp(roughI * 18.0, 1.35, 6.0) * radJitter;

        int validSpecNbrs = 0;
        float selfMisSum = 0.0;
        float3 nbrSpecSum = 0.0;
        float nbrWSum = 0.0;

        [unroll] for (int k = 0; k < 2; ++k)
        {
            float ang = theta0 + 1.0472 + float(k) * 2.3999632;
            float r = baseSpecR * SpecRingMul[k];
            int2 q = halfPixel + int2(round(float2(cos(ang), sin(ang)) * r));
            if (any(q < 0) || any(q >= extent) || all(q == halfPixel)) continue;

            float4 qSpec = rtInputA.Load(int3(q, 0));
            float zJ = qSpec.w;
            if (zJ <= 0.0 || abs(zJ - zI) > max(0.12, 0.22 * zI)) continue;

            int2 fullPxJ = HalfToFullPixel(q, rtFlags.x);
            float dJ = sceneDepth.Load(int3(fullPxJ, 0));
            if (dJ >= 1.0) continue;
            float roughJ;
            if (!UnpackSceneRoughness(sceneMaterial.Load(int3(fullPxJ, 0)).a, roughJ)) continue;
            if (abs(roughI - roughJ) > 0.08) continue;

            float3 nJ = DecodeOctNormal(sceneNormal.Load(int3(fullPxJ, 0)));
            if (dot(nI, nJ) < 0.92) continue;

            float3 xJ = WorldPosFromView(ViewPosAt(FullUv(fullPxJ), dJ));
            if (abs(dot(nI, xJ - xI)) > max(0.025, 0.02 * zI)) continue;

            float3 oJ = xJ + nJ * max(rtTracingParams.z, zJ * 0.0015);
            float3 vJ = SafeUnit(cameraWorld - xJ, nJ);
            float alphaJ = roughJ * roughJ;
            float3 dirJ = ReconstructSpecRayDir(q, rtFlags.x, vJ, nJ, roughJ);
            float4 resJ = UnpackHitNorm4(rtInputC.Load(int3(q, 0)));
            float hitTSpecJ = rtInputRgA.Load(int3(q, 0)).x;
            bool hasHitJ = (resJ.z <= 1.5 && hitTSpecJ > 0.004);

            float pI = 0.0, pJ = 0.0, wPair = 0.0;
            if (hasHitJ)
            {
                float3 hitNJ = DecodeOctNormal(resJ.zw);
                float3 hitPosJ = oJ + dirJ * hitTSpecJ;
                float3 toHit = hitPosJ - oI;
                float distI = length(toHit);
                if (distI <= 0.004) continue;
                float3 dirItoJ = toHit / distI;
                float cosNI = dot(nI, dirItoJ);
                float cosHI = dot(hitNJ, -dirItoJ);
                float cosHJ = dot(hitNJ, -dirJ);
                if (cosNI <= 0.005 || cosHI <= 0.002 || cosHJ <= 0.002) continue;
                pJ = EvalGgxVndfPdf(vJ, nJ, alphaJ, dirJ) * cosHJ / max(hitTSpecJ * hitTSpecJ, 1e-4);
                pI = EvalGgxVndfPdf(vI, nI, alphaI, dirItoJ) * cosHI / max(distI * distI, 1e-4);
                if (pI <= 1e-7 || pJ <= 1e-7) continue;
                wPair = pI / max(pI + pJ, 1e-12);
                if (wPair < 0.025) continue;

                float3 safeT = hitPosJ + hitNJ * max(0.008, hitTSpecJ * 0.0025);
                float3 toS = safeT - oI;
                float dS = length(toS);
                if (dS > 0.008 && TraceAnyHitShadow(oI, toS / dS, max(0.004, dS * 0.992 - 0.005)))
                    continue;
            }
            else
            {
                pJ = EvalGgxVndfPdf(vJ, nJ, alphaJ, dirJ);
                pI = EvalGgxVndfPdf(vI, nI, alphaI, dirJ);
                if (pI <= 1e-6 || pJ <= 1e-6) continue;
                wPair = pI / max(pI + pJ, 1e-12);
                if (wPair < 0.025) continue;
                if (hasSelfSpecHit && TraceAnyHitShadow(oI, dirJ, rtTracingParams.y))
                    continue;
            }

            float pSelfAtJ = 0.0;
            if (hasSelfSpecHit)
            {
                float3 toSelfFromJ = selfSpecHitPos - oJ;
                float distJ = length(toSelfFromJ);
                if (distJ > 0.004)
                {
                    float3 dirJtoSelf = toSelfFromJ / distJ;
                    float cosHJ2 = dot(selfSpecHitN, -dirJtoSelf);
                    if (dot(nJ, dirJtoSelf) > 0.005 && cosHJ2 > 0.002)
                        pSelfAtJ = EvalGgxVndfPdf(vJ, nJ, alphaJ, dirJtoSelf) * cosHJ2 / max(distJ * distJ, 1e-4);
                }
            }
            else
            {
                pSelfAtJ = EvalGgxVndfPdf(vJ, nJ, alphaJ, selfSpecDir);
            }

            validSpecNbrs += 1;
            selfMisSum += (pSelfAreaI > 1e-10) ? (pSelfAreaI / max(pSelfAreaI + pSelfAtJ, 1e-12)) : 0.5;
            nbrSpecSum += qSpec.rgb * wPair;
            nbrWSum += wPair;
        }

        if (validSpecNbrs > 0)
        {
            float invKs = 1.0 / float(validSpecNbrs);
            float wSelf = selfMisSum * invKs;
            float wNbr = nbrWSum * invKs;
            float3 reusedSpec = (selfSpec.rgb * wSelf + nbrSpecSum * invKs) / max(1e-6, wSelf + wNbr);
            rtOutB[halfPixel] = float4(clamp(reusedSpec, -32.0, 64.0), zI);
        }
        else
        {
            rtOutB[halfPixel] = selfSpec;
        }
    }
}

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

groupshared float4 gsIndTempSpecZ[100]; // 10x10 共享瓦片 (spec.rgb, z)
groupshared float4 gsIndTempGiHit[100]; // 10x10 共享瓦片 (gi.rgb, specHitT)
groupshared float3 gsIndTempN[100];     // 10x10 共享瓦片 (decodedN.xyz)

[numthreads(8, 8, 1)]
void CSTemporalIndirect(uint3 groupId : SV_GroupID, uint3 localId : SV_GroupThreadID,
                        uint3 dispatchId : SV_DispatchThreadID, uint tid : SV_GroupIndex)
{
    int2 extent = int2(rtPassParams.yz);
    int2 basePx = int2(groupId.x * 8u, groupId.y * 8u) - 1;
    for (uint idx = tid; idx < 100u; idx += 64u)
    {
        uint lyU = idx / 10u;
        uint lxU = idx - lyU * 10u;
        int2 q = clamp(basePx + int2(int(lxU), int(lyU)), int2(0, 0), extent - 1);
        float4 sS = rtInputA.Load(int3(q, 0));
        gsIndTempSpecZ[idx] = sS;
        if (sS.w > 0.0)
        {
            float3 sG = rtInputB.Load(int3(q, 0)).rgb;
            float sHit = rtInputRgA.Load(int3(q, 0)).x;
            int2 qFull = HalfToFullPixel(q, rtFlags.x);
            gsIndTempGiHit[idx] = float4(sG, sHit);
            gsIndTempN[idx] = DecodeOctNormal(sceneNormal.Load(int3(qFull, 0)));
        }
        else
        {
            gsIndTempGiHit[idx] = 0.0;
            gsIndTempN[idx] = float3(0.0, 1.0, 0.0);
        }
    }
    GroupMemoryBarrierWithGroupSync();

    int2 halfPixel = int2(dispatchId.xy);
    if (any(halfPixel >= extent)) return;

    int lx = int(localId.x) + 1;
    int ly = int(localId.y) + 1;
    uint cIdx = uint(ly * 10 + lx);
    float4 currSpec = gsIndTempSpecZ[cIdx];
    if (currSpec.w <= 0.0)
    {
        rtOutA[halfPixel] = 0.0;
        rtOutB[halfPixel] = 0.0;
        rtOutC[halfPixel] = 0.0;
        rtVisibilityOut[halfPixel] = float2(rtTracingParams.y, rtTracingParams.y);
        return;
    }

    float4 currGiHit = gsIndTempGiHit[cIdx];
    float4 currGi = float4(currGiHit.rgb, 0.0);
    float2 currHitT = float2(currGiHit.w, rtInputRgA.Load(int3(halfPixel, 0)).y);

    int2 fullPixel = HalfToFullPixel(halfPixel, rtFlags.x);
    float depth = sceneDepth.Load(int3(fullPixel, 0));
    float3 viewPos = ViewPosAt(FullUv(fullPixel), depth);
    float3 worldPos = WorldPosFromView(viewPos);
    float2 currOctN = sceneNormal.Load(int3(fullPixel, 0));
    float3 currN = gsIndTempN[cIdx];
    float rough;
    UnpackSceneRoughness(sceneMaterial.Load(int3(fullPixel, 0)).a, rough);

    float3 specM1 = 0.0, specM2 = 0.0, giM1 = 0.0, giM2 = 0.0;
    float boxW = 0.0;
    float minCos3x3 = 1.0;
    float minSpecHit3x3 = max(currHitT.x, 0.005);
    float boxDepthTol = max(0.08, currSpec.w * 0.06);
    [unroll] for (int dy = -1; dy <= 1; ++dy)
    {
        [unroll] for (int dx = -1; dx <= 1; ++dx)
        {
            uint nIdx = uint((ly + dy) * 10 + (lx + dx));
            float4 sS = gsIndTempSpecZ[nIdx];
            if (sS.w <= 0.0 || abs(sS.w - currSpec.w) > boxDepthTol) continue;
            float4 sGH = gsIndTempGiHit[nIdx];
            float3 sSpecComp = CompressSpecHdr(sS.rgb);
            specM1 += sSpecComp;
            specM2 += sSpecComp * sSpecComp;
            giM1 += sGH.rgb;
            giM2 += sGH.rgb * sGH.rgb;
            boxW += 1.0;
            if (dx != 0 || dy != 0)
                minCos3x3 = min(minCos3x3, saturate(dot(currN, gsIndTempN[nIdx])));
            if (sGH.w > 0.004) minSpecHit3x3 = min(minSpecHit3x3, sGH.w);
        }
    }
    specM1 /= max(1.0, boxW);
    specM2 /= max(1.0, boxW);
    giM1 /= max(1.0, boxW);
    giM2 /= max(1.0, boxW);
    float3 specStd = sqrt(max(0.0, specM2 - specM1 * specM1));
    float3 giStd = sqrt(max(0.0, giM2 - giM1 * giM1));

    // 方案 A：表面曲率与粗糙度联合门控（平面光滑表面启用虚拟像点重投影，强曲面自动平滑回退表面重投影）
    float flatFactor = saturate((minCos3x3 - 0.985) / 0.012) * saturate((0.55 - rough) / 0.35);

    float3 accumSpec = currSpec.rgb;
    float3 accumGi = currGi.rgb;
    float2 accumHitT = currHitT;
    float histLen = 1.0;
    float varEst = max(Luminance(specStd) * 2.0, Luminance(giStd));

    if ((uint(round(rtTemporalParams.y)) & 2u) != 0u)
    {
        float2 currUv = FullUv(fullPixel);
        int2 halfScale = max(int2(1, 1), int2(round(rtViewport.xy * rtHalfViewport.zw)));
        uint prevPhase = ((rtExtraFlags.y & 1u) != 0u) ? ((rtExtraFlags.y >> 2u) & 3u) : ((rtFlags.x - 1u) & 3u);
        int2 prevSub = int2(int(prevPhase & 1u), int((prevPhase >> 1u) & 1u)) * (halfScale.x >= 4 ? 2 : 1);
        float2 prevSubOff = (float2(prevSub) + 0.5) / float2(halfScale);

        float3 hSpecSum = 0.0, hGiSum = 0.0;
        float2 hHitSum = 0.0;
        float hVarSum = 0.0, hLenSum = 0.0, wSum = 0.0;
        float2 prevUv = currUv;
        bool hasSurfUv = false;

        float4 prevClip = mul(rtPreviousClipFromWorld, float4(worldPos, 1.0));
        bool camUvOk = (prevClip.w > 1e-6);
        float2 camPrevUv = camUvOk ? (prevClip.xy / prevClip.w * float2(0.5, -0.5) + 0.5) : currUv;
        float2 objVel = sceneVelocity.Load(int3(fullPixel, 0));
        bool hasObjVel = all(abs(objVel) <= 1.5);
        float objectMotion = 0.0;
        if (hasObjVel || camUvOk)
        {
            prevUv = hasObjVel ? (currUv + objVel) : camPrevUv;
            objectMotion = (hasObjVel && camUvOk) ? length(prevUv - camPrevUv) : 0.0;
            flatFactor *= saturate(1.0 - objectMotion * 40.0);
            if (all(prevUv >= 0.0) && all(prevUv < 1.0))
            {
                hasSurfUv = true;
                float2 prevTexel = prevUv * float2(extent) - prevSubOff;
                int2 baseTc = int2(floor(prevTexel));
                float2 f = frac(prevTexel);
                float depthTol = max(0.08, currSpec.w * (0.08 + min(0.35, objectMotion * 4.0)));

                [unroll] for (int oy = 0; oy <= 1; ++oy)
                {
                    [unroll] for (int ox = 0; ox <= 1; ++ox)
                    {
                        float bw = (ox == 0 ? 1.0 - f.x : f.x) * (oy == 0 ? 1.0 - f.y : f.y);
                        if (bw < 1e-4) continue;
                        int2 tc = clamp(baseTc + int2(ox, oy), int2(0, 0), extent - 1);
                        float4 pSpec = rtInputC.Load(int3(tc, 0));
                        if (pSpec.w <= 0.0 || abs(pSpec.w - currSpec.w) > depthTol) continue;
                        float3 prevN;
                        float pHistLen, pVar;
                        UnpackIndMoments(rtInputE.Load(int3(tc, 0)), prevN, pHistLen, pVar);
                        if (dot(currN, prevN) < 0.82) continue;
                        float4 pGi = rtInputD.Load(int3(tc, 0));
                        float2 pHit = rtInputRgB.Load(int3(tc, 0));
                        hSpecSum += pSpec.rgb * bw;
                        hGiSum += pGi.rgb * bw;
                        hHitSum += pHit * bw;
                        hVarSum += max(0.0, pVar) * bw;
                        hLenSum += max(1.0, pHistLen) * bw;
                        wSum += bw;
                    }
                }
            }
        }

        // 方案 A：虚拟反射像点重投影（沿视线推进 surfaceDist + specHitT，匹配平面光滑反射的真实视差运动）
        float3 hSpecVirt = 0.0;
        float wSumV = 0.0;
        float2 prevUvV = prevUv;
        if (flatFactor > 0.05 && currHitT.x > 0.005 && rtIndirectFlags.x != 0u)
        {
            float3 cameraWorld = mul(rtWorldFromView, float4(0.0, 0.0, 0.0, 1.0)).xyz;
            float3 surfVec = worldPos - cameraWorld;
            float surfDist = length(surfVec);
            float virtHitT = min(currHitT.x, minSpecHit3x3 * 1.35);
            float3 virtWorldPos = cameraWorld + (surfVec / max(surfDist, 1e-4)) * (surfDist + virtHitT);
            float4 prevClipV = mul(rtPreviousClipFromWorld, float4(virtWorldPos, 1.0));
            if (prevClipV.w > 1e-6)
            {
                prevUvV = prevClipV.xy / prevClipV.w * float2(0.5, -0.5) + 0.5;
                if (all(prevUvV >= 0.0) && all(prevUvV < 1.0))
                {
                    float2 prevTexelV = prevUvV * float2(extent) - prevSubOff;
                    int2 baseTcV = int2(floor(prevTexelV));
                    float2 fV = frac(prevTexelV);
                    float virtDepthTol = max(0.15, currSpec.w * 0.25);
                    [unroll] for (int oy = 0; oy <= 1; ++oy)
                    {
                        [unroll] for (int ox = 0; ox <= 1; ++ox)
                        {
                            float bw = (ox == 0 ? 1.0 - fV.x : fV.x) * (oy == 0 ? 1.0 - fV.y : fV.y);
                            if (bw < 1e-4) continue;
                            int2 tcV = clamp(baseTcV + int2(ox, oy), int2(0, 0), extent - 1);
                            float4 pSpecV = rtInputC.Load(int3(tcV, 0));
                            if (pSpecV.w <= 0.0 || abs(pSpecV.w - currSpec.w) > virtDepthTol) continue;
                            float3 prevNV = DecodeOctNormal(rtInputE.Load(int3(tcV, 0)).xy * 2.0 - 1.0);
                            if (dot(currN, prevNV) < 0.94) continue;
                            hSpecVirt += pSpecV.rgb * bw;
                            wSumV += bw;
                        }
                    }
                }
            }
        }

        bool useVirtSpec = (wSumV > 0.15 && flatFactor > 0.05);
        if (wSum > 0.05 || useVirtSpec)
        {
            float3 prevSpecRaw = useVirtSpec
                ? ((wSum > 0.05) ? lerp(hSpecSum / wSum, hSpecVirt / wSumV, flatFactor) : (hSpecVirt / wSumV))
                : (hSpecSum / wSum);
            float2 activeSpecUv = useVirtSpec ? prevUvV : (hasSurfUv ? prevUv : currUv);
            float specMotion = length(activeSpecUv - currUv);
            float motionCalm = saturate(1.0 - specMotion * 35.0);
            float specBoxSigma = lerp(1.45, 2.25, motionCalm * flatFactor);

            float3 prevSpecComp = CompressSpecHdr(prevSpecRaw);
            float3 clampedSpecComp = clamp(prevSpecComp, specM1 - specBoxSigma * specStd, specM1 + specBoxSigma * specStd);
            float spClampDelta = Luminance(abs(prevSpecComp - clampedSpecComp));
            float spRefLum = Luminance(abs(specM1)) + 0.08;

            float giClampDelta = 0.0;
            float giRefLum = Luminance(giM1) + 0.12;
            float3 clampedGi = currGi.rgb;
            if (wSum > 0.05)
            {
                float3 prevGiAvg = hGiSum / wSum;
                clampedGi = clamp(prevGiAvg, max(0.0, giM1 - 1.35 * giStd), giM1 + 1.35 * giStd);
                giClampDelta = Luminance(abs(prevGiAvg - clampedGi));
            }
            float clampSeverity = saturate(max(giClampDelta / giRefLum, spClampDelta / spRefLum) - 0.35);

            // 稳态光滑平面高光允许最高 0.915 累积（配合方案 B 等效 40+ SPP），动景/曲面/光突变瞬间自动回落零拖尾
            float glossCalm = max(motionCalm * flatFactor, saturate(rough * 2.0));
            float baseSpecBlend = clamp(lerp(0.70, 0.915, glossCalm) * (rtTemporalParams.x / 0.90), 0.0, 0.915);
            float specBlend = baseSpecBlend * (1.0 - 0.65 * clampSeverity);
            float3 accumSpecComp = lerp(CompressSpecHdr(currSpec.rgb), clampedSpecComp, specBlend);
            accumSpec = clamp(ExpandSpecHdr(accumSpecComp), -32.0, 64.0);

            if (wSum > 0.05)
            {
                float baseGiBlend = clamp(rtTemporalParams.x, 0.0, 0.92);
                float giBlend = baseGiBlend * (1.0 - 0.70 * clampSeverity);
                accumGi = lerp(currGi.rgb, clampedGi, giBlend);
                accumHitT = lerp(currHitT, hHitSum / wSum, 0.70 * (1.0 - 0.5 * clampSeverity));
                varEst = lerp(varEst, hVarSum / wSum, 0.75 * (1.0 - 0.5 * clampSeverity));
                float rawNextLen = min(24.0, (hLenSum / wSum) + 1.0);
                histLen = max(1.0, lerp(rawNextLen, 1.0, clampSeverity * 0.85));
            }
        }
    }

    rtOutA[halfPixel] = float4(accumSpec, currSpec.w);
    rtOutB[halfPixel] = float4(accumGi, max(1e-4, varEst));
    rtOutC[halfPixel] = PackIndMoments(currOctN, histLen, max(1e-4, varEst));
    rtVisibilityOut[halfPixel] = accumHitT;
}

[numthreads(8, 8, 1)]
void CSATrousIndirect(uint3 dispatchId : SV_DispatchThreadID)
{
    int2 halfPixel = int2(dispatchId.xy);
    int2 extent = int2(rtPassParams.yz);
    if (any(halfPixel >= extent)) return;

    float4 centerSpec = rtInputA.Load(int3(halfPixel, 0));
    float4 centerGi = rtInputB.Load(int3(halfPixel, 0));
    if (centerSpec.w <= 0.0)
    {
        rtOutA[halfPixel] = 0.0;
        rtOutB[halfPixel] = 0.0;
        return;
    }

    int2 fullPixel = HalfToFullPixel(halfPixel, rtFlags.x);
    float3 centerN = DecodeOctNormal(sceneNormal.Load(int3(fullPixel, 0)));
    float rough;
    UnpackSceneRoughness(sceneMaterial.Load(int3(fullPixel, 0)).a, rough);

    int stepSize = max(1, int(rtPassParams.x));
    float sigmaZ = max(0.04, centerSpec.w * 0.015 * float(stepSize));
    float mRawW = rtInputC.Load(int3(halfPixel, 0)).w;
    float varMetric = max(0.02, (mRawW * mRawW) * 4.0);
    float sigmaGiL = max(0.06, 3.5 * varMetric);
    float sigmaSpecL = max(0.04, (0.5 + 4.0 * rough) * varMetric);
    bool blurSpec = rough > 0.09;

    const float kw[5] = { 1.0 / 16.0, 4.0 / 16.0, 6.0 / 16.0, 4.0 / 16.0, 1.0 / 16.0 };
    float centerKw = kw[2] * kw[2];
    float3 sumSpec = centerSpec.rgb * centerKw;
    float3 sumGi = centerGi.rgb * centerKw;
    float wSpecSum = centerKw;
    float wGiSum = centerKw;
    float centerGiLum = Luminance(centerGi.rgb);

    [unroll] for (int oy = -2; oy <= 2; ++oy)
    {
        [unroll] for (int ox = -2; ox <= 2; ++ox)
        {
            if (ox == 0 && oy == 0) continue;
            int2 q = halfPixel + int2(ox, oy) * stepSize;
            if (any(q < 0) || any(q >= extent)) continue;

            float4 qSpec = rtInputA.Load(int3(q, 0));
            if (qSpec.w <= 0.0) continue;
            float4 qGi = rtInputB.Load(int3(q, 0));

            int2 qFull = HalfToFullPixel(q, rtFlags.x);
            float3 qN = DecodeOctNormal(sceneNormal.Load(int3(qFull, 0)));
            float cosN = saturate(dot(centerN, qN));
            if (cosN < 0.70) continue;

            float dz = abs(qSpec.w - centerSpec.w) / sigmaZ;
            float wZ = exp(-0.5 * dz * dz);
            float k = kw[ox + 2] * kw[oy + 2] * wZ;

            float wGi = k * pow(cosN, 16.0) * exp(-abs(Luminance(qGi.rgb) - centerGiLum) / sigmaGiL);
            sumGi += qGi.rgb * wGi;
            wGiSum += wGi;

            if (blurSpec)
            {
                float specLobePower = lerp(64.0, 12.0, saturate(rough));
                float wS = k * pow(cosN, specLobePower) * exp(-Luminance(abs(qSpec.rgb - centerSpec.rgb)) / sigmaSpecL);
                sumSpec += qSpec.rgb * wS;
                wSpecSum += wS;
            }
        }
    }

    rtOutA[halfPixel] = float4(blurSpec ? (sumSpec / max(1e-6, wSpecSum)) : centerSpec.rgb, centerSpec.w);
    rtOutB[halfPixel] = float4(sumGi / max(1e-6, wGiSum), centerSpec.w);
}

// ============================================================================
// 阶段 3：几何预处理（16B 压缩顶点一次解压 + 80B 骨骼蒙皮逐帧变换 -> 标准 48B Vertex）
//         与水面/透明玻璃混合 DXR 反射（t32）
// ============================================================================

[numthreads(64, 1, 1)]
void CSDecompressVertices(uint3 dispatchId : SV_DispatchThreadID)
{
    uint vIdx = dispatchId.x;
    if (vIdx >= rtPassParams.y) return;

    uint4 w = rtGeomSrcVb.Load4(vIdx * 16u);
    float3 pos = float3(float(w.x & 0xFFFFu), float(w.x >> 16u), float(w.y & 0xFFFFu)) * (1.0 / 65535.0);
    float2 octEnc = float2(float((w.y >> 16u) & 0xFFu), float((w.y >> 24u) & 0xFFu)) * (2.0 / 255.0) - 1.0;
    float3 nrm = DecodeOctNormal(octEnc);
    float2 uv = float2(f16tof32(w.z & 0xFFFFu), f16tof32(w.z >> 16u));
    float4 tan = float4(
        float(w.w & 0xFFu),
        float((w.w >> 8u) & 0xFFu),
        float((w.w >> 16u) & 0xFFu),
        float((w.w >> 24u) & 0xFFu)) * (2.0 / 255.0) - 1.0;

    uint dstOff = vIdx * 48u;
    rtGeomDstVb.Store3(dstOff + 0u, asuint(pos));
    rtGeomDstVb.Store3(dstOff + 12u, asuint(nrm));
    rtGeomDstVb.Store2(dstOff + 24u, asuint(uv));
    rtGeomDstVb.Store4(dstOff + 32u, asuint(tan));
}

[numthreads(64, 1, 1)]
void CSSkinVertices(uint3 dispatchId : SV_DispatchThreadID)
{
    uint vIdx = dispatchId.x;
    if (vIdx >= rtPassParams.y) return;
    uint jointCount = max(1u, rtPassParams.z);

    uint srcOff = vIdx * 80u;
    float3 inPos = asfloat(rtGeomSrcVb.Load3(srcOff + 0u));
    float3 inNrm = asfloat(rtGeomSrcVb.Load3(srcOff + 12u));
    float2 inUv  = asfloat(rtGeomSrcVb.Load2(srcOff + 24u));
    float4 inTan = asfloat(rtGeomSrcVb.Load4(srcOff + 32u));
    uint2 jPacked = rtGeomSrcVb.Load2(srcOff + 48u);
    uint4 joints = uint4(jPacked.x & 0xFFFFu, jPacked.x >> 16u, jPacked.y & 0xFFFFu, jPacked.y >> 16u);
    float4 weights = asfloat(rtGeomSrcVb.Load4(srcOff + 64u));

    float4 row0 = 0.0, row1 = 0.0, row2 = 0.0;
    float wTotal = 0.0;
    [unroll] for (uint k = 0u; k < 4u; ++k)
    {
        float wk = weights[k];
        if (abs(wk) < 1e-8) continue;
        uint j = min(joints[k], jointCount - 1u);
        uint mOff = j * 48u;
        row0 += asfloat(rtGeomSkinPalette.Load4(mOff + 0u)) * wk;
        row1 += asfloat(rtGeomSkinPalette.Load4(mOff + 16u)) * wk;
        row2 += asfloat(rtGeomSkinPalette.Load4(mOff + 32u)) * wk;
        wTotal += wk;
    }
    if (abs(wTotal) < 1e-6)
    {
        row0 = float4(1.0, 0.0, 0.0, 0.0);
        row1 = float4(0.0, 1.0, 0.0, 0.0);
        row2 = float4(0.0, 0.0, 1.0, 0.0);
    }

    float4 p4 = float4(inPos, 1.0);
    float3 outPos = float3(dot(row0, p4), dot(row1, p4), dot(row2, p4));
    float3 outNrm = SafeUnit(float3(dot(row0.xyz, inNrm), dot(row1.xyz, inNrm), dot(row2.xyz, inNrm)), inNrm);
    float3 outTanXyz = SafeUnit(float3(dot(row0.xyz, inTan.xyz), dot(row1.xyz, inTan.xyz), dot(row2.xyz, inTan.xyz)), inTan.xyz);

    uint dstOff = vIdx * 48u;
    rtGeomDstVb.Store3(dstOff + 0u, asuint(outPos));
    rtGeomDstVb.Store3(dstOff + 12u, asuint(outNrm));
    rtGeomDstVb.Store2(dstOff + 24u, asuint(inUv));
    rtGeomDstVb.Store4(dstOff + 32u, asuint(float4(outTanXyz, inTan.w)));
}

void LoadClosestTransSurface(Texture2D<float4> depthTex, Texture2D<float4> surfTex,
    int2 px, int vScale, int2 fullExtent,
    out int2 bestFullPx, out float transD, out float2 transOctN, out float rough)
{
    bestFullPx = min(px * vScale, fullExtent - 1);
    transD = 1.0;
    transOctN = float2(2.0, 2.0);
    rough = 0.045;
    for (int sy = 0; sy < vScale; ++sy)
    {
        for (int sx = 0; sx < vScale; ++sx)
        {
            int2 fp = min(px * vScale + int2(sx, sy), fullExtent - 1);
            float4 packedSurf = surfTex.Load(int3(fp, 0));
            if (packedSurf.a < 0.5) continue;
            float dSub = depthTex.Load(int3(fp, 0)).x;
            if (dSub < transD)
            {
                transD = dSub;
                transOctN = packedSurf.xy * 2.0 - 1.0;
                rough = max(0.045, packedSurf.z);
                bestFullPx = fp;
            }
        }
    }
}

[numthreads(8, 8, 1)]
void CSTraceTransparentReflections(uint3 dispatchId : SV_DispatchThreadID)
{
    int2 pixel = int2(dispatchId.xy);
    int2 extent = int2(rtPassParams.yz);
    if (any(pixel >= extent)) return;

    int vScale = max(1, int(rtPassParams.x));
    int2 fullExtent = int2(rtViewport.xy);
    int2 bestFullPx;
    float transD;
    float2 transOctN;
    float rough;
    LoadClosestTransSurface(rtInputA, rtInputB, pixel, vScale, fullExtent, bestFullPx, transD, transOctN, rough);

    if (transD >= 1.0 || any(abs(transOctN) > 1.5) || rough > rtTracingParams.w)
    {
        rtOutA[pixel] = float4(0.0, 0.0, 0.0, 0.0);
        return;
    }

    float3 viewPos = ViewPosAt(FullUv(bestFullPx), transD);
    float viewDist = max(1e-4, -viewPos.z);
    float3 worldPos = WorldPosFromView(viewPos);
    float3 worldNormal = DecodeOctNormal(transOctN);
    float3 cameraWorld = mul(rtWorldFromView, float4(0.0, 0.0, 0.0, 1.0)).xyz;
    float3 toCam = cameraWorld - worldPos;
    float camDist = max(1e-3, length(toCam));
    float3 viewDir = SafeUnit(toCam, worldNormal);
    float3 rayOrigin = worldPos + worldNormal * max(rtTracingParams.z, viewDist * 0.002);

    float3 mirrorDir = reflect(-viewDir, worldNormal);
    float2 uRis = SampleSequence2D(uint2(pixel), rtFlags.x, 7u);
    float3 reflSum = 0.0;
    float validHits = 0.0;

    if (rough <= 0.065)
    {
        // 光滑镜面玻璃/平静水面：单条确定性反射光线零噪点锐利成像
        float hitT = rtTracingParams.y;
        float3 hitN = 0.0;
        float4 traced = EvaluateSceneRay(rayOrigin, mirrorDir, rtTracingParams.y, rough, true, uRis.x, false, hitT, hitN);
        if (traced.w > 0.5)
        {
            reflSum = clamp(traced.rgb, 0.0, 64.0);
            validHits = 1.0;
        }
    }
    else
    {
        // 毛玻璃/波纹粗糙水面：2 条 180° 对偶低差异受限 GGX VNDF 光线（含几何-天空轮廓混合能量守恒）
        float3 tBasis, bBasis;
        BuildOrthonormalBasis(worldNormal, tBasis, bBasis);
        float3 vLocal = SafeUnit(float3(dot(viewDir, tBasis), dot(viewDir, bBasis), max(1e-4, dot(viewDir, worldNormal))), float3(0.0, 0.0, 1.0));
        float lobeAlpha = min(rough, 0.24);
        lobeAlpha *= lobeAlpha;
        float2 u0 = SampleSequence2D(uint2(pixel), rtFlags.x, 19u);
        float3 totalRadSum = 0.0;

        [unroll] for (uint s = 0u; s < 2u; ++s)
        {
            float2 us = (s == 0u) ? u0 : frac(u0 + 0.5);
            float3 hLocal = SampleGgxVndf(vLocal, lobeAlpha, us);
            float3 hWorld = SafeUnit(tBasis * hLocal.x + bBasis * hLocal.y + worldNormal * hLocal.z, worldNormal);
            float3 dir = reflect(-viewDir, hWorld);
            if (dot(worldNormal, dir) <= 1e-3) dir = mirrorDir;
            float hitT = rtTracingParams.y;
            float3 hitN = 0.0;
            float4 traced = EvaluateSceneRay(rayOrigin, dir, rtTracingParams.y, rough, true, frac(uRis.x + 0.5 * float(s)), false, hitT, hitN);
            totalRadSum += clamp(traced.rgb, 0.0, 64.0);
            if (traced.w > 0.5)
                validHits += 1.0;
        }
        if (validHits > 0.0)
            reflSum = totalRadSum;
    }

    if (validHits > 0.0)
    {
        float roughFade = 1.0 - smoothstep(rtTracingParams.w * 0.75, rtTracingParams.w, rough);
        float strength = max(0.0, rtStrengths.z) * roughFade;
        rtOutA[pixel] = float4((reflSum * 0.5) * (rough <= 0.065 ? 2.0 : 1.0) * strength, camDist);
    }
    else
    {
        rtOutA[pixel] = float4(0.0, 0.0, 0.0, -camDist);
    }
}

// 半分辨率透明反射双边空间降噪（光滑镜面/平静水面零模糊早退，毛玻璃/粗糙波纹水面 9-Tap Karis 保边降噪，仅在有效命中邻域间插值防止天空零值污染黑边）
[numthreads(8, 8, 1)]
void CSFilterTransparentReflections(uint3 dispatchId : SV_DispatchThreadID)
{
    int2 pixel = int2(dispatchId.xy);
    int2 extent = int2(rtPassParams.yz);
    if (any(pixel >= extent)) return;

    float4 cRaw = rtInputA.Load(int3(pixel, 0));
    if (cRaw.a <= 0.0)
    {
        rtOutA[pixel] = cRaw;
        return;
    }

    int vScale = max(1, int(rtPassParams.x));
    int2 fullExtent = int2(rtViewport.xy);
    int2 cBestFp;
    float cTransD;
    float2 cOctN;
    float rough;
    LoadClosestTransSurface(rtInputC, rtInputB, pixel, vScale, fullExtent, cBestFp, cTransD, cOctN, rough);

    if (rough <= 0.065 || cTransD >= 1.0 || any(abs(cOctN) > 1.5))
    {
        rtOutA[pixel] = cRaw;
        return;
    }

    float3 cN = DecodeOctNormal(cOctN);
    float cDist = cRaw.a;
    float distTol = max(0.08, cDist * 0.045);
    int stepPx = (rough > 0.18) ? 2 : 1;

    float cW = 1.0 / (1.0 + Luminance(cRaw.rgb) * 0.20);
    float3 sumRgb = cRaw.rgb * cW;
    float sumW = cW;

    [unroll] for (int dy = -1; dy <= 1; ++dy)
    {
        [unroll] for (int dx = -1; dx <= 1; ++dx)
        {
            if (dx == 0 && dy == 0) continue;
            int2 q = clamp(pixel + int2(dx, dy) * stepPx, int2(0, 0), extent - 1);
            float4 qRaw = rtInputA.Load(int3(q, 0));
            if (qRaw.a <= 0.0 || abs(qRaw.a - cDist) > distTol) continue;

            int2 qBestFp;
            float qTransD;
            float2 qOctN;
            float qRoughDummy;
            LoadClosestTransSurface(rtInputC, rtInputB, q, vScale, fullExtent, qBestFp, qTransD, qOctN, qRoughDummy);
            if (qTransD >= 1.0 || any(abs(qOctN) > 1.5)) continue;

            float cosN = saturate(dot(cN, DecodeOctNormal(qOctN)));
            if (cosN < 0.85) continue;

            float3 qRgb = max(qRaw.rgb, 0.0);
            float kSpatial = (dx == 0 || dy == 0) ? 0.65 : 0.42;
            float kDepth = exp(-abs(qRaw.a - cDist) / max(0.03, cDist * 0.02));
            float c4 = cosN * cosN;
            c4 *= c4;
            float kKaris = 1.0 / (1.0 + Luminance(qRgb) * 0.20);
            float w = kSpatial * kDepth * (c4 * c4) * kKaris;
            sumRgb += qRgb * w;
            sumW += w;
        }
    }

    rtOutA[pixel] = float4(sumRgb / max(sumW, 1e-5), cDist);
}

// ============================================================================
// 阶段 4：多局部光硬件直接光面阴影 (ReSTIR DI: Point / Spot / Rectangle Area Lights)
//   - 64-bit RG32_UINT 紧凑蓄水池（12b lightIdx | 5b M | 15b 无符号 FP16 W, 16b uArea | 16b octN）
//   - R11G11B10_FLOAT 直接漫反射/高光输出 + 无偏 Pairwise-MIS 空间复用
// ============================================================================

uint2 PackDiReservoir(uint lightIdx, uint mCount, bool shadowVerified, float2 uArea, float weightW, float2 octN)
{
    uint wHalf = f32tof16(clamp(weightW, 0.0, 4096.0)) & 0x7FFFu;
    uint vBit = shadowVerified ? (1u << 16u) : 0u;
    uint x = (min(lightIdx, 0xFFFu)) | (min(mCount, 0xFu) << 12u) | vBit | (wHalf << 17u);
    uint ux = min(255u, uint(round(saturate(uArea.x) * 255.0)));
    uint uy = min(255u, uint(round(saturate(uArea.y) * 255.0)));
    uint nx = min(255u, uint(round(saturate(octN.x * 0.5 + 0.5) * 255.0)));
    uint ny = min(255u, uint(round(saturate(octN.y * 0.5 + 0.5) * 255.0)));
    uint y = ux | (uy << 8u) | (nx << 16u) | (ny << 24u);
    return uint2(x, y);
}

void UnpackDiReservoir(uint2 packed, out uint lightIdx, out uint mCount, out bool shadowVerified, out float2 uArea, out float weightW, out float2 octN)
{
    lightIdx = packed.x & 0xFFFu;
    mCount = (packed.x >> 12u) & 0xFu;
    shadowVerified = ((packed.x >> 16u) & 1u) != 0u;
    weightW = f16tof32((packed.x >> 17u) & 0x7FFFu);
    if (!isfinite(weightW) || weightW < 0.0) weightW = 0.0;
    uArea = float2(float(packed.y & 0xFFu), float((packed.y >> 8u) & 0xFFu)) * (1.0 / 255.0);
    octN = float2(float((packed.y >> 16u) & 0xFFu), float((packed.y >> 24u) & 0xFFu)) * (2.0 / 255.0) - 1.0;
}

float LinearViewDistAt(int2 fullPx)
{
    float d = sceneDepth.Load(int3(fullPx, 0));
    return (d < 1.0) ? max(1e-4, -ViewPosAt(FullUv(fullPx), d).z) : 0.0;
}

bool EvaluatePolymorphicLightSample(uint lightIdx, float2 uArea, float3 worldPos, float3 N, float3 V,
    float3 albedo, float metal, float rough,
    out float3 outDiffDemod, out float3 outSpecDemod, out float outTargetPdf,
    out float3 outToLight, out float outDist)
{
    outDiffDemod = 0.0;
    outSpecDemod = 0.0;
    outTargetPdf = 0.0;
    outToLight = float3(0.0, 1.0, 0.0);
    outDist = 0.0;

    uint polyCount = rtExtraFlags.y >> 16u;
    if (lightIdx >= polyCount) return false;

    RTPolymorphicLight L = rtLights[lightIdx];
    uint lType = uint(round(L.radianceType.w));
    float3 leAtten = 0.0;

    if (lType <= 1u)
    {
        float3 centerDelta = L.posRadius.xyz - worldPos;
        float centerSq = dot(centerDelta, centerDelta);
        float range = max(0.05, L.posRadius.w);
        if (centerSq >= range * range) return false;

        float invCenterDist = rsqrt(max(centerSq, 1e-6));
        float centerDist = centerSq * invCenterDist;
        float3 centerDir = centerDelta * invCenterDist;

        float ratio = centerSq / (range * range);
        float win = saturate(1.0 - ratio * ratio);
        float atten = (win * win) / max(centerSq, 0.0025);
        if (lType == 1u)
        {
            float cosAng = dot(-centerDir, L.dirSoftRadius.xyz);
            float innerC = L.aux0.x;
            float outerC = L.aux0.y;
            if (cosAng < outerC) return false;
            float cone = saturate((cosAng - outerC) / max(innerC - outerC, 1e-6));
            atten *= (innerC > outerC) ? (cone * cone * (3.0 - 2.0 * cone)) : step(outerC, cosAng);
        }
        if (atten <= 1e-7) return false;

        float softR = min(max(0.0, L.dirSoftRadius.w), centerDist * 0.35);
        if (softR > 1e-5)
        {
            float3 lt, lb;
            BuildOrthonormalBasis(centerDir, lt, lb);
            float diskR = sqrt(saturate(uArea.x)) * softR;
            float sPhi, cPhi;
            sincos(2.0 * Pi * uArea.y, sPhi, cPhi);
            float3 samplePos = L.posRadius.xyz + (lt * cPhi + lb * sPhi) * diskR;
            float3 delta = samplePos - worldPos;
            float distSq = max(dot(delta, delta), 1e-5);
            float invDist = rsqrt(distSq);
            outDist = distSq * invDist;
            outToLight = delta * invDist;
        }
        else
        {
            outDist = centerDist;
            outToLight = centerDir;
        }
        leAtten = L.radianceType.rgb * atten;
    }
    else
    {
        float3 halfU = L.dirSoftRadius.xyz;
        float area = L.dirSoftRadius.w;
        float3 halfV = L.aux0.xyz;
        float3 emitN = SafeUnit(cross(halfU, halfV), float3(0.0, 0.0, 1.0));
        if (dot(emitN, worldPos - L.posRadius.xyz) <= 0.0) return false;

        float2 q = saturate(uArea) * 2.0 - 1.0;
        float3 samplePos = L.posRadius.xyz + halfU * q.x + halfV * q.y;
        float3 delta = samplePos - worldPos;
        float distSq = max(dot(delta, delta), 1e-4);
        outDist = sqrt(distSq);
        outToLight = delta / outDist;
        float emitCos = saturate(dot(emitN, -outToLight));
        if (emitCos <= 1e-5) return false;
        leAtten = L.radianceType.rgb * (area * emitCos / distSq);
    }

    float nl = saturate(dot(N, outToLight));
    if (nl <= 1e-5) return false;

    float nv = max(saturate(dot(N, V)), 1e-4);
    float3 H = SafeUnit(V + outToLight, N);
    float nh = saturate(dot(N, H));
    float vh = saturate(dot(V, H));
    float om = 1.0 - vh;
    float om2 = om * om;
    float om5 = om2 * om2 * om;

    float3 f0 = lerp(float3(0.04, 0.04, 0.04), albedo, metal);
    float3 fresnel = f0 + (1.0 - f0) * om5;
    float fDielectric = 0.04 + 0.96 * om5;

    float alpha = max(0.045, rough);
    alpha = alpha * alpha;
    float a2 = max(1e-6, alpha * alpha);
    float divisor = nh * nh * (a2 - 1.0) + 1.0;
    float D = a2 / max(Pi * divisor * divisor, 1e-12);
    float visG = 0.5 / max(nl * sqrt(nv * nv * (1.0 - a2) + a2) + nv * sqrt(nl * nl * (1.0 - a2) + a2), 1e-8);

    float3 specFull = D * visG * fresnel * nl * leAtten;
    float3 specTint = lerp(float3(1.0, 1.0, 1.0), max(albedo, 0.02), metal);
    outSpecDemod = specFull / specTint;
    outDiffDemod = ((1.0 - fDielectric) / Pi) * nl * leAtten;

    float3 fullContrib = outDiffDemod * albedo * (1.0 - metal) + specFull;
    outTargetPdf = Luminance(fullContrib);
    return outTargetPdf > 1e-7;
}

groupshared uint gsTileMinDepthU;
groupshared uint gsTileMaxDepthU;
groupshared float3 gsTileCorners[8];
groupshared float3 gsTileBMin;
groupshared float3 gsTileBMax;
groupshared uint gsTileValidCount;
groupshared uint gsTileLightCount;
groupshared uint gsTileLightRaw[31];
groupshared uint gsTileLightSorted[31];

// 16x16 屏幕瓦片凸视锥切片 8 顶点 3D AABB 精确多态光源预剔除（仅对深度标量归约 + 8 次矩阵反投影，全 Wave4..64 兼容，比逐像素反投影省 32 倍算力！）
[numthreads(16, 16, 1)]
void CSBuildLightTiles(uint3 groupId : SV_GroupID, uint3 localId : SV_GroupThreadID, uint tid : SV_GroupIndex)
{
    if (tid == 0u)
    {
        gsTileMinDepthU = 0x7F800000u;
        gsTileMaxDepthU = 0u;
        gsTileValidCount = 0u;
        gsTileLightCount = 0u;
    }
    GroupMemoryBarrierWithGroupSync();

    int2 extent = int2(rtPassParams.yz);
    int2 pixel = int2(groupId.xy * 16u + localId.xy);
    bool validSurf = false;
    float d = 1.0;
    if (all(pixel < extent))
    {
        int2 gPx = VisToFullPixel(pixel, rtFlags.x);
        d = sceneDepth.Load(int3(gPx, 0));
        validSurf = (d >= 0.0 && d < 1.0);
        if (d == 0.0) d = 0.0;
    }

    uint dMinWave = WaveActiveMin(validSurf ? asuint(d) : 0x7F800000u);
    uint dMaxWave = WaveActiveMax(validSurf ? asuint(d) : 0u);
    if (WaveActiveAnyTrue(validSurf) && WaveIsFirstLane())
    {
        InterlockedAdd(gsTileValidCount, 1u);
        InterlockedMin(gsTileMinDepthU, dMinWave);
        InterlockedMax(gsTileMaxDepthU, dMaxWave);
    }
    GroupMemoryBarrierWithGroupSync();

    int baseOutX = int(groupId.x) * 16;
    int outY = int(groupId.y);
    uint polyCount = rtExtraFlags.y >> 16u;
    if (gsTileValidCount == 0u || polyCount == 0u)
    {
        if (tid == 0u)
            rtOutU0[int2(baseOutX, outY)] = 0u;
        return;
    }

    // 透视视锥切片 [uv0, uv1] x [minD, maxD] 在 3D 世界空间为严格凸六面体，极值必在 8 个顶点取得（前 8 线程各算 1 顶点，Wave4/WARP 100% 兼容）
    if (tid < 8u)
    {
        float scaleF = float(max(1, int(rtExtraFlags.z)));
        float2 uv0 = saturate((float2(groupId.xy * 16u) * scaleF) * rtViewport.zw);
        float2 uv1 = saturate((float2((groupId.xy + 1u) * 16u) * scaleF) * rtViewport.zw);
        float minD = asfloat(gsTileMinDepthU);
        float maxD = asfloat(gsTileMaxDepthU);
        float2 cUv = float2(((tid & 1u) != 0u) ? uv1.x : uv0.x, ((tid & 2u) != 0u) ? uv1.y : uv0.y);
        float cD = ((tid & 4u) != 0u) ? maxD : minD;
        gsTileCorners[tid] = WorldPosFromView(ViewPosAt(cUv, cD));
    }
    GroupMemoryBarrierWithGroupSync();

    if (tid == 0u)
    {
        float3 cMin = gsTileCorners[0];
        float3 cMax = cMin;
        [unroll] for (uint c = 1u; c < 8u; ++c)
        {
            float3 p = gsTileCorners[c];
            cMin = min(cMin, p);
            cMax = max(cMax, p);
        }
        gsTileBMin = cMin - 1e-3;
        gsTileBMax = cMax + 1e-3;
    }
    GroupMemoryBarrierWithGroupSync();

    float3 bMin = gsTileBMin;
    float3 bMax = gsTileBMax;

    for (uint lIdx = tid; lIdx < polyCount; lIdx += 256u)
    {
        RTPolymorphicLight L = rtLights[lIdx];
        if (all(L.radianceType.rgb <= 0.0)) continue;
        uint lType = uint(round(L.radianceType.w));
        bool overlaps = true;
        if (lType <= 1u)
        {
            float3 closest = clamp(L.posRadius.xyz, bMin, bMax);
            float3 delta = closest - L.posRadius.xyz;
            float range = max(0.05, L.posRadius.w);
            if (dot(delta, delta) >= range * range)
                overlaps = false;
            if (overlaps && lType == 1u && L.aux0.y > 0.0)
            {
                float3 sDir = L.dirSoftRadius.xyz;
                float3 pCorner = float3(
                    sDir.x >= 0.0 ? bMax.x : bMin.x,
                    sDir.y >= 0.0 ? bMax.y : bMin.y,
                    sDir.z >= 0.0 ? bMax.z : bMin.z);
                if (dot(sDir, pCorner - L.posRadius.xyz) <= 0.0)
                    overlaps = false;
            }
        }
        else
        {
            float3 emitN = SafeUnit(cross(L.dirSoftRadius.xyz, L.aux0.xyz), float3(0.0, 0.0, 1.0));
            float3 pCorner = float3(
                emitN.x >= 0.0 ? bMax.x : bMin.x,
                emitN.y >= 0.0 ? bMax.y : bMin.y,
                emitN.z >= 0.0 ? bMax.z : bMin.z);
            if (dot(emitN, pCorner - L.posRadius.xyz) <= 0.0)
                overlaps = false;
        }
        if (overlaps)
        {
            uint dst;
            InterlockedAdd(gsTileLightCount, 1u, dst);
            if (dst < 31u)
                gsTileLightRaw[dst] = lIdx;
        }
    }
    GroupMemoryBarrierWithGroupSync();

    uint cnt = gsTileLightCount;
    if (cnt > 31u)
    {
        if (tid == 0u)
            rtOutU0[int2(baseOutX, outY)] = 0xFFFFu;
        return;
    }
    if (cnt == 0u)
    {
        if (tid == 0u)
            rtOutU0[int2(baseOutX, outY)] = 0u;
        return;
    }

    if (tid < cnt)
    {
        uint myId = gsTileLightRaw[tid];
        uint rank = 0u;
        for (uint j = 0u; j < cnt; ++j)
            if (gsTileLightRaw[j] < myId) ++rank;
        gsTileLightSorted[rank] = myId;
    }
    GroupMemoryBarrierWithGroupSync();

    uint wordCount = (cnt + 2u) >> 1u;
    if (tid < wordCount)
    {
        if (tid == 0u)
        {
            rtOutU0[int2(baseOutX, outY)] = cnt | (gsTileLightSorted[0] << 16u);
        }
        else
        {
            uint i0 = tid * 2u - 1u;
            uint lo = gsTileLightSorted[i0];
            uint hi = (i0 + 1u < cnt) ? gsTileLightSorted[i0 + 1u] : 0u;
            rtOutU0[int2(baseOutX + int(tid), outY)] = lo | (hi << 16u);
        }
    }
}

[numthreads(8, 8, 1)]
void CSRestirDiTemporal(uint3 dispatchId : SV_DispatchThreadID)
{
    int cbStep = max(1, int(rtPassParams.x));
    int2 extent = int2(rtPassParams.yz);
    int parity = (cbStep > 1) ? int((dispatchId.y + rtFlags.x) & 1u) : 0;
    int2 pixel = int2(int(dispatchId.x) * cbStep + parity, int(dispatchId.y));
    if (any(pixel >= extent)) return;

    int2 tileCoord = pixel >> 4;
    bool hasTileBuffer = (rtPassParams.w != 0u);
    uint tileWord0 = hasTileBuffer ? rtInputU1.Load(int3(tileCoord.x * 16, tileCoord.y, 0)) : 0xFFFFu;
    uint tileCount = tileWord0 & 0xFFFFu;
    if (hasTileBuffer && tileCount == 0u)
    {
        rtReservoirOut[pixel] = uint2(0u, 0u);
        return;
    }

    uint polyCount = rtExtraFlags.y >> 16u;
    int2 gPx = VisToFullPixel(pixel, rtFlags.x);
    float depth = sceneDepth.Load(int3(gPx, 0));
    if (depth >= 1.0 || polyCount == 0u)
    {
        rtReservoirOut[pixel] = uint2(0u, 0u);
        return;
    }

    float3 albedo;
    float metal, rough;
    if (!UnpackSceneMaterial(sceneMaterial.Load(int3(gPx, 0)), albedo, metal, rough))
    {
        rtReservoirOut[pixel] = uint2(0u, 0u);
        return;
    }
    albedo = max(albedo, 0.02);

    float3 viewPos = ViewPosAt(FullUv(gPx), depth);
    float viewDist = max(1e-4, -viewPos.z);
    float3 worldPos = WorldPosFromView(viewPos);
    float2 currOctN = sceneNormal.Load(int3(gPx, 0));
    float3 N = DecodeOctNormal(currOctN);
    float3 cameraWorld = mul(rtWorldFromView, float4(0.0, 0.0, 0.0, 1.0)).xyz;
    float3 V = SafeUnit(cameraWorld - worldPos, N);
    float3 rayOrigin = worldPos + N * max(rtTracingParams.z, viewDist * 0.0015);

    const uint kMaxStratified = 4u;
    bool useTileList = (tileCount != 0xFFFFu);
    uint activeCount = useTileList ? tileCount : polyCount;
    bool enumerateAll = (activeCount <= kMaxStratified);
    uint candCount = enumerateAll ? activeCount : kMaxStratified;
    uint chosenLight = 0u;
    float2 chosenUv = float2(0.5, 0.5);
    float chosenPdf = 0.0;
    float3 chosenDir = float3(0.0, 1.0, 0.0);
    float chosenDist = 0.0;
    float wSum = 0.0;
    bool chosenVerified = false;

    uint baseHash = HashPixel(uint2(pixel), rtFlags.x * 131u + 17u);
    float rng = float(baseHash & 0xFFFFu) / 65536.0;

    [loop] for (uint c = 0u; c < candCount; ++c)
    {
        float2 uPick = SampleSequence2D(uint2(pixel), rtFlags.x, 12u + c * 2u);
        float2 uArea = SampleSequence2D(uint2(pixel), rtFlags.x, 13u + c * 2u);
        uint rawSlot = enumerateAll
            ? c
            : min(activeCount - 1u, uint(frac(uPick.x + float(c) * (1.0 / float(kMaxStratified))) * float(activeCount)));
        uint lIdx = rawSlot;
        if (useTileList)
        {
            if (rawSlot == 0u)
            {
                lIdx = tileWord0 >> 16u;
            }
            else
            {
                uint wIdx = (rawSlot + 1u) >> 1u;
                uint packedPair = rtInputU1.Load(int3(tileCoord.x * 16 + int(wIdx), tileCoord.y, 0));
                lIdx = ((rawSlot & 1u) != 0u) ? (packedPair & 0xFFFFu) : (packedPair >> 16u);
            }
        }

        float3 dDemod, sDemod, lDir;
        float tPdf, lDist;
        if (EvaluatePolymorphicLightSample(lIdx, uArea, worldPos, N, V, albedo, metal, rough,
                                           dDemod, sDemod, tPdf, lDir, lDist))
        {
            float wRis = enumerateAll ? tPdf : (tPdf * (float(activeCount) / float(kMaxStratified)));
            wSum += wRis;
            rng = frac(rng * 1.6180339 + uPick.y);
            if (rng * wSum < wRis)
            {
                chosenLight = lIdx;
                chosenUv = uArea;
                chosenPdf = tPdf;
                chosenDir = lDir;
                chosenDist = lDist;
            }
        }
    }

    float weightW = (chosenPdf > 1e-7) ? (wSum / chosenPdf) : 0.0;

    // 先解析时域历史蓄水池：若当前候选与上一帧已通过最终遮挡验证的点/聚光源完全同源，可安全省去冗余初始阴影射线（Pass 13 仍执行本帧精确阴影追踪）
    bool hasValidPrev = false;
    uint pLight = 0u, pM = 0u;
    float2 pArea = 0.0;
    float pW = 0.0, objMotion = 0.0;
    if ((uint(round(rtTemporalParams.y)) & 4u) != 0u)
    {
        float2 currUv = FullUv(gPx);
        float4 prevClip = mul(rtPreviousClipFromWorld, float4(worldPos, 1.0));
        bool camUvOk = (prevClip.w > 1e-6);
        float2 camPrevUv = camUvOk ? (prevClip.xy / prevClip.w * float2(0.5, -0.5) + 0.5) : currUv;
        float2 objVel = sceneVelocity.Load(int3(gPx, 0));
        bool hasObjVel = all(abs(objVel) <= 1.5);
        float2 prevUv = hasObjVel ? (currUv + objVel) : camPrevUv;
        objMotion = (hasObjVel && camUvOk) ? length(prevUv - camPrevUv) : 0.0;

        if ((hasObjVel || camUvOk) && all(prevUv >= 0.0) && all(prevUv < 1.0))
        {
            int visScaleT = max(1, int(rtExtraFlags.z));
            int2 prevSubT = VisSubOffset(visScaleT, rtFlags.x - 1u);
            float2 prevTexelF = prevUv * float2(extent) - (float2(prevSubT) + 0.5) / float(visScaleT);
            int py = clamp(int(round(prevTexelF.y)), 0, extent.y - 1);
            int px = clamp(int(round(prevTexelF.x)), 0, extent.x - 1);
            if (cbStep > 1)
            {
                int prevParity = int((uint(py) + rtFlags.x - 1u) & 1u);
                px = clamp(int(round((prevTexelF.x - float(prevParity)) * 0.5)) * 2 + prevParity, 0, extent.x - 1);
                if ((px & 1) != prevParity)
                    px = (px > 0) ? (px - 1) : min(1, extent.x - 1);
            }
            int2 prevPx = int2(px, py);
            bool pVerifiedDummy;
            float2 pOctN;
            UnpackDiReservoir(rtReservoirIn.Load(int3(prevPx, 0)), pLight, pM, pVerifiedDummy, pArea, pW, pOctN);
            float pZ;
            float2 pGeomOctDummy;
            UnpackVisGeom(rtInputU0.Load(int3(prevPx, 0)), pZ, pGeomOctDummy);
            float depthTol = max(0.06, viewDist * (0.06 + min(0.35, objMotion * 4.0)));
            hasValidPrev = (pM > 0u && pZ > 0.0 && abs(pZ - viewDist) <= depthTol && dot(N, DecodeOctNormal(pOctN)) >= 0.80);
        }
    }

    if (weightW > 0.0 && chosenDist > 0.004)
    {
        bool skipInitRay = hasValidPrev && (pW > 0.0) && (pLight == chosenLight) && (objMotion < 1e-3)
            && (uint(round(rtLights[chosenLight].radianceType.w)) <= 1u);
        if (!skipInitRay)
        {
            bool blocked = TraceAnyHitShadow(rayOrigin, chosenDir, max(0.003, chosenDist - 0.012));
            if (blocked && rtStrengths.x >= 0.999)
            {
                weightW = 0.0;
                chosenPdf = 0.0;
            }
            else if (!blocked)
            {
                chosenVerified = true;
            }
        }
    }
    // 即使候选被遮挡 (weightW == 0)，有效表面仍记录 M = 1 次规范抽样，使空域/时域半影边界无偏
    uint mCount = 1u;
    wSum = chosenPdf * weightW;

    if (hasValidPrev)
    {
        if (pW > 0.0 && pLight < polyCount)
        {
            uint clampedPM = min(pM, 12u);
            float3 dDemodP, sDemodP, lDirP;
            float tPdfP = 0.0, lDistP = 0.0;
            if (EvaluatePolymorphicLightSample(pLight, pArea, worldPos, N, V, albedo, metal, rough,
                                               dDemodP, sDemodP, tPdfP, lDirP, lDistP))
            {
                float wPrev = tPdfP * pW * float(clampedPM);
                wSum += wPrev;
                mCount += clampedPM;
                rng = frac(rng * 1.6180339 + 0.4179);
                if (wPrev > 0.0 && rng * wSum < wPrev)
                {
                    chosenLight = pLight;
                    chosenUv = pArea;
                    chosenPdf = tPdfP;
                    chosenVerified = false;
                }
            }
        }
        else
        {
            mCount += min(pM, 3u);
        }
    }

    float finalW = (chosenPdf > 1e-7 && mCount > 0u) ? min(wSum / (float(mCount) * chosenPdf), 4096.0) : 0.0;
    uint packedM = min(max(1u, mCount), 15u);
    rtReservoirOut[pixel] = PackDiReservoir(chosenLight, packedM, chosenVerified && (finalW > 0.0), chosenUv, finalW, currOctN);
}

[numthreads(8, 8, 1)]
void CSRestirDiSpatial(uint3 dispatchId : SV_DispatchThreadID)
{
    int cbStep = max(1, int(rtPassParams.x));
    int2 extent = int2(rtPassParams.yz);
    int parity = (cbStep > 1) ? int((dispatchId.y + rtFlags.x) & 1u) : 0;
    int2 pixel = int2(int(dispatchId.x) * cbStep + parity, int(dispatchId.y));
    if (any(pixel >= extent)) return;
    int2 outPx = (cbStep > 1) ? int2(dispatchId.xy) : pixel;

    uint polyCount = rtExtraFlags.y >> 16u;
    int2 gPx = VisToFullPixel(pixel, rtFlags.x);
    float depth = sceneDepth.Load(int3(gPx, 0));
    if (depth >= 1.0 || polyCount == 0u)
    {
        rtReservoirOut[pixel] = uint2(0u, 0u);
        rtOutA[outPx] = 0.0;
        rtOutB[outPx] = 0.0;
        return;
    }

    float3 albedo;
    float metal, rough;
    if (!UnpackSceneMaterial(sceneMaterial.Load(int3(gPx, 0)), albedo, metal, rough))
    {
        rtReservoirOut[pixel] = uint2(0u, 0u);
        rtOutA[outPx] = 0.0;
        rtOutB[outPx] = 0.0;
        return;
    }
    albedo = max(albedo, 0.02);

    float3 viewPos = ViewPosAt(FullUv(gPx), depth);
    float viewDist = max(1e-4, -viewPos.z);
    float3 worldPos = WorldPosFromView(viewPos);
    float2 currOctN = sceneNormal.Load(int3(gPx, 0));
    float3 N = DecodeOctNormal(currOctN);
    float3 cameraWorld = mul(rtWorldFromView, float4(0.0, 0.0, 0.0, 1.0)).xyz;
    float3 V = SafeUnit(cameraWorld - worldPos, N);
    float3 rayOrigin = worldPos + N * max(rtTracingParams.z, viewDist * 0.0015);

    uint selfLight, selfM;
    bool selfVerified;
    float2 selfUv, selfOctN;
    float selfW;
    UnpackDiReservoir(rtReservoirIn.Load(int3(pixel, 0)), selfLight, selfM, selfVerified, selfUv, selfW, selfOctN);
    selfM = max(1u, selfM);

    float3 selfDiff = 0.0, selfSpec = 0.0, selfDir = float3(0.0, 1.0, 0.0);
    float selfPdf = 0.0, selfDist = 0.0;
    if (selfW > 0.0 && selfLight < polyCount)
    {
        if (!EvaluatePolymorphicLightSample(selfLight, selfUv, worldPos, N, V, albedo, metal, rough,
                                            selfDiff, selfSpec, selfPdf, selfDir, selfDist))
        {
            selfW = 0.0;
            selfPdf = 0.0;
            selfVerified = false;
        }
    }
    else
    {
        selfW = 0.0;
        selfVerified = false;
    }

    float2 uSpatial = SampleSequence2D(uint2(pixel), rtFlags.x, 30u);
    float theta0 = uSpatial.x * (2.0 * Pi);
    float rng = uSpatial.y;
    bool diTempActive = ((uint(round(rtTemporalParams.y)) & 4u) != 0u);
    uint maxSpatialK = diTempActive ? 1u : 2u;
    float singleRadius = ((rtFlags.x & 1u) == 0u) ? 3.5 : 7.5;
    static const float SpatialRadii[2] = { 3.5, 8.5 };

    // NVIDIA RTXDI 工业级空域复用：首帧 2 邻域快速建场，时域有效帧 1 邻域黄金角对偶旋转（跨帧 2^N 指数级复合 >1000 样本，100% Warp 一致省半）
    int2 gQCoords[2];
    float3 qWorldPositions[2];
    float4 qMats[2];
    uint2 qPacked[2];
    bool qGeomOk[2];
    uint validK = 0u;
    float geomDepthTol = max(0.06, viewDist * 0.08);

    [loop] for (uint k = 0u; k < maxSpatialK; ++k)
    {
        float ang = theta0 + float(k) * 2.3999632;
        float rad = diTempActive ? singleRadius : SpatialRadii[k];
        int2 q = pixel + int2(round(float2(cos(ang), sin(ang)) * rad));
        if (cbStep > 1 && q.y >= 0 && q.y < extent.y)
        {
            int qParity = int((uint(q.y) + rtFlags.x) & 1u);
            q.x = (q.x & ~1) + qParity;
        }
        gQCoords[k] = int2(0, 0);
        qWorldPositions[k] = 0.0;
        qMats[k] = 0.0;
        qPacked[k] = uint2(0u, 0u);
        qGeomOk[k] = false;
        if (any(q < 0) || any(q >= extent) || all(q == pixel)) continue;

        uint2 pk = rtReservoirIn.Load(int3(q, 0));
        uint qLight, qM;
        bool qVer;
        float2 qArea, qOctN;
        float qW;
        UnpackDiReservoir(pk, qLight, qM, qVer, qArea, qW, qOctN);
        if (qM == 0u || dot(N, DecodeOctNormal(qOctN)) < 0.82) continue;

        int2 gQ = VisToFullPixel(q, rtFlags.x);
        float dQ = sceneDepth.Load(int3(gQ, 0));
        if (dQ >= 1.0) continue;
        float qZ = FastLinearViewZ(dQ);
        if (abs(qZ - viewDist) > geomDepthTol) continue;

        float4 qMat = float4(0.14142136, 0.14142136, 0.14142136, 17.0 / 255.0);
        float3 qWorldPos = worldPos;
        if (selfW > 0.0 || qW > 0.0)
        {
            qMat = sceneMaterial.Load(int3(gQ, 0));
            if (qMat.a < (0.5 / 255.0)) continue;
            qWorldPos = WorldPosFromView(ViewPosAt(FullUv(gQ), dQ));
        }

        gQCoords[k] = gQ;
        qWorldPositions[k] = qWorldPos;
        qMats[k] = qMat;
        qPacked[k] = pk;
        qGeomOk[k] = true;
        validK += 1u;
    }

    uint chosenLight = selfLight;
    float2 chosenUv = selfUv;
    float chosenPdf = selfPdf;
    float3 chosenDiff = selfDiff;
    float3 chosenSpec = selfSpec;
    float3 chosenDir = selfDir;
    float chosenDist = selfDist;
    bool chosenVerified = selfVerified;
    float wTotal = selfPdf * selfW;
    uint sumValidM = 0u;

    if (validK > 0u)
    {
        float mSelfSum = 0.0;
        float nbrWSum = 0.0;
        uint nbrLight = 0u;
        float2 nbrUv = float2(0.5, 0.5);
        float nbrPdf = 0.0, nbrDist = 0.0;
        float3 nbrDiff = 0.0, nbrSpec = 0.0, nbrDir = float3(0.0, 1.0, 0.0);
        bool nbrVerified = false;

        [loop] for (uint k = 0u; k < maxSpatialK; ++k)
        {
            if (!qGeomOk[k]) continue;

            uint qLight, qM;
            bool qVer;
            float2 qArea, qOctN;
            float qW;
            UnpackDiReservoir(qPacked[k], qLight, qM, qVer, qArea, qW, qOctN);
            uint qMc = (qW > 0.0) ? min(qM, 6u) : 1u;
            sumValidM += qMc;

            float3 qAlbedo;
            float qMetal, qRough;
            UnpackSceneMaterial(qMats[k], qAlbedo, qMetal, qRough);
            qAlbedo = max(qAlbedo, 0.02);
            float3 qWorldPos = qWorldPositions[k];
            float3 qN = DecodeOctNormal(qOctN);
            float3 qV = SafeUnit(cameraWorld - qWorldPos, qN);

            float tPdfSelfAtQ = 0.0;
            bool hasSelfAtQ = false;
            if (selfW > 0.0 && selfPdf > 1e-7)
            {
                float3 dDummy, sDummy, dirDummy;
                float distDummy = 0.0;
                EvaluatePolymorphicLightSample(selfLight, selfUv, qWorldPos, qN, qV, qAlbedo, qMetal, qRough,
                                               dDummy, sDummy, tPdfSelfAtQ, dirDummy, distDummy);
                hasSelfAtQ = true;
                mSelfSum += (float(selfM) * selfPdf)
                    / max(float(validK * qMc) * tPdfSelfAtQ + float(selfM) * selfPdf, 1e-12);
            }

            if (qW > 0.0 && qLight < polyCount)
            {
                bool sameSampleAsSelf = hasSelfAtQ && (qLight == selfLight)
                    && (uint(round(rtLights[qLight].radianceType.w)) <= 1u || all(abs(qArea - selfUv) < 1e-3));
                float3 dDemodQ = 0.0, sDemodQ = 0.0, lDirQ = float3(0.0, 1.0, 0.0);
                float tPdfQAtP = 0.0, lDistQ = 0.0, tPdfQAtQ = 0.0;
                bool evalOk = false;
                if (sameSampleAsSelf)
                {
                    dDemodQ = selfDiff;
                    sDemodQ = selfSpec;
                    tPdfQAtP = selfPdf;
                    lDirQ = selfDir;
                    lDistQ = selfDist;
                    tPdfQAtQ = tPdfSelfAtQ;
                    evalOk = true;
                }
                else if (EvaluatePolymorphicLightSample(qLight, qArea, worldPos, N, V, albedo, metal, rough,
                                                        dDemodQ, sDemodQ, tPdfQAtP, lDirQ, lDistQ) && tPdfQAtP > 1e-7)
                {
                    float3 dDummyQ, sDummyQ, dirDummyQ;
                    float distDummyQ = 0.0;
                    EvaluatePolymorphicLightSample(qLight, qArea, qWorldPos, qN, qV, qAlbedo, qMetal, qRough,
                                                   dDummyQ, sDummyQ, tPdfQAtQ, dirDummyQ, distDummyQ);
                    evalOk = true;
                }
                if (evalOk)
                {
                    float mNbr = (float(qMc) * tPdfQAtQ)
                        / max(float(validK * qMc) * tPdfQAtQ + float(selfM) * tPdfQAtP, 1e-12);
                    float wNbr = mNbr * tPdfQAtP * qW;
                    nbrWSum += wNbr;
                    rng = frac(rng * 1.6180339 + 0.5917);
                    if (wNbr > 0.0 && rng * nbrWSum < wNbr)
                    {
                        nbrLight = qLight;
                        nbrUv = qArea;
                        nbrPdf = tPdfQAtP;
                        nbrDiff = dDemodQ;
                        nbrSpec = sDemodQ;
                        nbrDir = lDirQ;
                        nbrDist = lDistQ;
                        nbrVerified = sameSampleAsSelf && selfVerified;
                    }
                }
            }
        }

        float wSelf = (selfW > 0.0 && selfPdf > 1e-7) ? ((mSelfSum / float(validK)) * selfPdf * selfW) : 0.0;
        wTotal = wSelf + nbrWSum;
        rng = frac(rng * 1.6180339 + 0.2718);
        if (nbrWSum > 0.0 && rng * max(wTotal, 1e-12) >= wSelf)
        {
            chosenLight = nbrLight;
            chosenUv = nbrUv;
            chosenPdf = nbrPdf;
            chosenDiff = nbrDiff;
            chosenSpec = nbrSpec;
            chosenDir = nbrDir;
            chosenDist = nbrDist;
            chosenVerified = nbrVerified;
        }
    }

    float finalW = (chosenPdf > 1e-7 && wTotal > 0.0) ? min(wTotal / chosenPdf, 4096.0) : 0.0;
    float3 outDiff = 0.0;
    float3 outSpec = 0.0;

    if (finalW > 0.0 && chosenDist > 0.004)
    {
        // 若当前胜出样本已是本像素本帧通过原点可见性验证的初始候选，零误差跳过第二次重复阴影光线
        bool occluded = chosenVerified ? false : TraceAnyHitShadow(rayOrigin, chosenDir, max(0.003, chosenDist - 0.012));
        float vis = occluded ? (1.0 - saturate(rtStrengths.x)) : 1.0;
        if (occluded && rtStrengths.x >= 0.999)
            finalW = 0.0;
        else if (!occluded)
            chosenVerified = true;
        if (vis > 0.0)
        {
            outDiff = min(chosenDiff * (finalW * vis), 64.0);
            outSpec = min(chosenSpec * (finalW * vis), 64.0);
        }
    }

    uint packedM = min(selfM + sumValidM, 15u);
    rtReservoirOut[pixel] = PackDiReservoir(chosenLight, packedM, false, chosenUv, finalW, currOctN);
    rtOutA[outPx] = float4(outDiff, 0.0);
    rtOutB[outPx] = float4(outSpec, 0.0);
}

groupshared float4 gsDiDiffZ[180]; // 18x10 (Halo=1) 共享瓦片 (diff.rgb, viewDist)
groupshared float3 gsDiSpec[180];  // 18x10 共享瓦片 (spec.rgb)
groupshared float4 gsDiNorm[180];  // 18x10 共享瓦片 (decodedN.xyz, activeFlag)

// Pass 14: 独立编译轻量级 16x8 共享内存棋盘格重建 + 3x3 方差矩 + R11G11B10F 32-bit 时域累积
[numthreads(16, 8, 1)]
void CSRestirDiDenoise(uint3 groupId : SV_GroupID, uint3 localId : SV_GroupThreadID,
                       uint3 dispatchId : SV_DispatchThreadID, uint tid : SV_GroupIndex)
{
    int2 extent = int2(rtPassParams.yz);
    bool writeCurrGeom = ((rtPassParams.w & 2u) != 0u);
    int cbStep = max(1, int(rtPassParams.x));
    int2 basePx0 = int2(groupId.x * 16u, groupId.y * 8u) - 1;

    for (uint idx = tid; idx < 180u; idx += 128u)
    {
        uint lyU = idx / 18u;
        uint lxU = idx - lyU * 18u;
        int2 q = clamp(basePx0 + int2(int(lxU), int(lyU)), int2(0, 0), extent - 1);
        float qZ = -1.0;
        float2 qOctN = 0.0;
        if (writeCurrGeom)
        {
            int2 gQ = VisToFullPixel(q, rtFlags.x);
            float qD = sceneDepth.Load(int3(gQ, 0));
            if (qD < 1.0 && sceneMaterial.Load(int3(gQ, 0)).a >= (0.5 / 255.0))
            {
                qZ = FastLinearViewZ(qD);
                qOctN = sceneNormal.Load(int3(gQ, 0));
            }
        }
        else
        {
            UnpackVisGeom(rtInputU1.Load(int3(q, 0)), qZ, qOctN);
            if (qZ > 0.0)
            {
                int2 gQ = VisToFullPixel(q, rtFlags.x);
                if (sceneMaterial.Load(int3(gQ, 0)).a < (0.5 / 255.0))
                    qZ = -1.0;
            }
        }
        bool qActive = (cbStep <= 1) || (((uint(q.x) + uint(q.y) + rtFlags.x) & 1u) == 0u);
        float3 dVal = 0.0, sVal = 0.0;
        if (qZ > 0.0 && qActive)
        {
            int2 rawQ = (cbStep > 1) ? int2(q.x >> 1, q.y) : q;
            dVal = rtInputA.Load(int3(rawQ, 0)).rgb;
            sVal = rtInputB.Load(int3(rawQ, 0)).rgb;
        }
        gsDiDiffZ[idx] = float4(dVal, qZ);
        gsDiSpec[idx] = sVal;
        gsDiNorm[idx] = float4((qZ > 0.0) ? DecodeOctNormal(qOctN) : float3(0.0, 1.0, 0.0), qActive ? 1.0 : 0.0);
    }
    GroupMemoryBarrierWithGroupSync();

    int2 pixel = int2(dispatchId.xy);
    if (any(pixel >= extent)) return;

    int lx = int(localId.x) + 1;
    int ly = int(localId.y) + 1;
    uint cIdx = uint(ly * 18 + lx);
    float4 cDiffZ = gsDiDiffZ[cIdx];
    float viewDist = cDiffZ.w;
    if (viewDist <= 0.0)
    {
        rtOutA[pixel] = 0.0;
        rtOutB[pixel] = 0.0;
        rtOutC[pixel] = 0.0;
        if (writeCurrGeom) rtOutU0[pixel] = 0u;
        return;
    }

    int2 gPx = VisToFullPixel(pixel, rtFlags.x);
    if (writeCurrGeom)
        rtOutU0[pixel] = PackVisGeom(viewDist, sceneNormal.Load(int3(gPx, 0)));

    float4 cNormAct = gsDiNorm[cIdx];
    float3 currN = cNormAct.xyz;
    bool isActivePx = (cNormAct.w > 0.5);
    bool hasSpatialEst = isActivePx;
    float3 currDiff = cDiffZ.rgb;
    float3 currSpec = gsDiSpec[cIdx];
    float geomTol = max(0.06, viewDist * 0.08);

    if (!isActivePx)
    {
        static const int2 Card4[4] = { int2(-1, 0), int2(1, 0), int2(0, -1), int2(0, 1) };
        float cwSum = 0.0;
        [unroll] for (uint c = 0u; c < 4u; ++c)
        {
            uint nIdx = uint((ly + Card4[c].y) * 18 + (lx + Card4[c].x));
            float4 nNormAct = gsDiNorm[nIdx];
            if (nNormAct.w < 0.5) continue;
            float4 nDiffZ = gsDiDiffZ[nIdx];
            float cqZ = nDiffZ.w;
            if (cqZ <= 0.0 || abs(cqZ - viewDist) > geomTol) continue;
            float cosCq = saturate(dot(currN, nNormAct.xyz));
            if (cosCq < 0.78) continue;
            float cw = exp(-abs(cqZ - viewDist) / max(0.02, viewDist * 0.025)) * (cosCq * cosCq * cosCq * cosCq);
            currDiff += nDiffZ.rgb * cw;
            currSpec += gsDiSpec[nIdx] * cw;
            cwSum += cw;
        }
        if (cwSum > 1e-5)
        {
            currDiff /= cwSum;
            currSpec /= cwSum;
            hasSpatialEst = true;
        }
    }

    float3 dM1 = 0.0, dM2 = 0.0, sM1 = 0.0, sM2 = 0.0;
    float boxW = 0.0;
    [unroll] for (int dy = -1; dy <= 1; ++dy)
    {
        [unroll] for (int dx = -1; dx <= 1; ++dx)
        {
            uint nIdx = uint((ly + dy) * 18 + (lx + dx));
            if (gsDiNorm[nIdx].w < 0.5) continue;
            float4 qDiffZ = gsDiDiffZ[nIdx];
            if (qDiffZ.w <= 0.0 || abs(qDiffZ.w - viewDist) > geomTol) continue;
            float3 qDc = CompressSpecHdr(qDiffZ.rgb);
            float3 qSc = CompressSpecHdr(gsDiSpec[nIdx]);
            dM1 += qDc; dM2 += qDc * qDc;
            sM1 += qSc; sM2 += qSc * qSc;
            boxW += 1.0;
        }
    }
    bool hasBoxEst = (boxW >= 0.5);
    if (!hasBoxEst)
    {
        dM1 = CompressSpecHdr(currDiff); dM2 = dM1 * dM1;
        sM1 = CompressSpecHdr(currSpec); sM2 = sM1 * sM1;
    }
    else
    {
        dM1 /= boxW; dM2 /= boxW;
        sM1 /= boxW; sM2 /= boxW;
    }
    float3 dStd = sqrt(max(0.0, dM2 - dM1 * dM1));
    float3 sStd = sqrt(max(0.0, sM2 - sM1 * sM1));
    float varEst = max(Luminance(dStd), Luminance(sStd));

    float3 accumDiff = currDiff;
    float3 accumSpec = currSpec;

    if ((uint(round(rtTemporalParams.y)) & 4u) != 0u)
    {
        float2 currUv = FullUv(gPx);
        float2 objVel = sceneVelocity.Load(int3(gPx, 0));
        bool hasObjVel = all(abs(objVel) <= 1.5);
        bool stationary = hasObjVel && all(abs(objVel) < 1e-6);
        float2 prevUv = currUv;
        float objMotion = 0.0;
        bool camUvOk = stationary;
        if (!stationary)
        {
            float depth = sceneDepth.Load(int3(gPx, 0));
            float3 viewPos = ViewPosAt(currUv, depth);
            float3 worldPos = WorldPosFromView(viewPos);
            float4 prevClip = mul(rtPreviousClipFromWorld, float4(worldPos, 1.0));
            camUvOk = (prevClip.w > 1e-6);
            float2 camPrevUv = camUvOk ? (prevClip.xy / prevClip.w * float2(0.5, -0.5) + 0.5) : currUv;
            prevUv = hasObjVel ? (currUv + objVel) : camPrevUv;
            objMotion = (hasObjVel && camUvOk) ? length(prevUv - camPrevUv) : 0.0;
        }

        if ((hasObjVel || camUvOk) && all(prevUv >= 0.0) && all(prevUv < 1.0))
        {
            int visScaleD = max(1, int(rtExtraFlags.z));
            int2 prevSubD = VisSubOffset(visScaleD, rtFlags.x - 1u);
            float2 prevTexel = prevUv * float2(extent) - (float2(prevSubD) + 0.5) / float(visScaleD);
            int2 baseTc = int2(floor(prevTexel));
            float2 f = frac(prevTexel);
            float3 hDiff = 0.0, hSpec = 0.0;
            float wSum = 0.0;
            float depthTol = max(0.06, viewDist * (0.06 + min(0.35, objMotion * 4.0)));

            [unroll] for (int oy = 0; oy <= 1; ++oy)
            {
                [unroll] for (int ox = 0; ox <= 1; ++ox)
                {
                    float bw = (ox == 0 ? 1.0 - f.x : f.x) * (oy == 0 ? 1.0 - f.y : f.y);
                    if (bw < 1e-4) continue;
                    int2 tc = clamp(baseTc + int2(ox, oy), int2(0, 0), extent - 1);
                    float refZ;
                    float2 prevOctN;
                    UnpackVisGeom(rtInputU0.Load(int3(tc, 0)), refZ, prevOctN);
                    if (refZ <= 0.0 || abs(refZ - viewDist) > depthTol) continue;
                    if (dot(currN, DecodeOctNormal(prevOctN)) < 0.72) continue;
                    hDiff += rtInputC.Load(int3(tc, 0)).rgb * bw;
                    hSpec += rtInputD.Load(int3(tc, 0)).rgb * bw;
                    wSum += bw;
                }
            }
            if (wSum > 0.05)
            {
                if (!hasSpatialEst)
                {
                    if (hasBoxEst)
                    {
                        float3 prevDc = clamp(CompressSpecHdr(hDiff / wSum), dM1 - 1.95 * dStd, dM1 + 1.95 * dStd);
                        float3 prevSc = clamp(CompressSpecHdr(hSpec / wSum), sM1 - 1.95 * sStd, sM1 + 1.95 * sStd);
                        accumDiff = clamp(ExpandSpecHdr(prevDc), 0.0, 64.0);
                        accumSpec = clamp(ExpandSpecHdr(prevSc), 0.0, 64.0);
                    }
                    else
                    {
                        accumDiff = clamp(hDiff / wSum, 0.0, 64.0);
                        accumSpec = clamp(hSpec / wSum, 0.0, 64.0);
                    }
                }
                else
                {
                    float sigmaMul = isActivePx ? 1.65 : 1.95;
                    float3 prevDc = clamp(CompressSpecHdr(hDiff / wSum), dM1 - sigmaMul * dStd, dM1 + sigmaMul * dStd);
                    float3 prevSc = clamp(CompressSpecHdr(hSpec / wSum), sM1 - sigmaMul * sStd, sM1 + sigmaMul * sStd);
                    float baseBlend = isActivePx ? (rtTemporalParams.x * 0.94) : (rtTemporalParams.x * 0.98);
                    float blend = clamp(baseBlend, 0.0, isActivePx ? 0.88 : 0.91);
                    accumDiff = clamp(ExpandSpecHdr(lerp(CompressSpecHdr(currDiff), prevDc, blend)), 0.0, 64.0);
                    accumSpec = clamp(ExpandSpecHdr(lerp(CompressSpecHdr(currSpec), prevSc, blend)), 0.0, 64.0);
                }
            }
        }
    }

    rtOutA[pixel] = float4(accumDiff, 0.0);
    rtOutB[pixel] = float4(accumSpec, 0.0);
    rtOutC[pixel] = float4(saturate(sqrt(max(0.0, varEst))), 0.0, 0.0, 1.0);
}

// Pass 15: 独立编译零 LDS 满占空比 9-Tap 保边空间降噪（天空/自发光/暗部零方差早退 + L1 32-bit 纹理按需读取）
[numthreads(8, 8, 1)]
void CSRestirDiSpatialFilter(uint3 dispatchId : SV_DispatchThreadID)
{
    int2 pixel = int2(dispatchId.xy);
    int2 extent = int2(rtPassParams.yz);
    if (any(pixel >= extent)) return;

    float2 varValid = rtInputC.Load(int3(pixel, 0)).xw;
    if (varValid.y < 0.5)
    {
        rtOutA[pixel] = 0.0;
        rtOutB[pixel] = 0.0;
        return;
    }

    int2 gCenter = VisToFullPixel(pixel, rtFlags.x);
    float rough;
    if (!UnpackSceneRoughness(sceneMaterial.Load(int3(gCenter, 0)).a, rough))
    {
        rtOutA[pixel] = 0.0;
        rtOutB[pixel] = 0.0;
        return;
    }

    float3 cDiff = rtInputA.Load(int3(pixel, 0)).rgb;
    float3 cSpec = rtInputB.Load(int3(pixel, 0)).rgb;
    // 3x3 邻域压缩域标准差 < 1.6%（已由多帧时域蓄水池+时域累积充分收敛，或全暗阴影区）：零空间模糊保锐直接输出
    if (varValid.x < 0.016)
    {
        rtOutA[pixel] = float4(cDiff, 1.0);
        rtOutB[pixel] = float4(cSpec, 1.0);
        return;
    }

    float centerZ;
    float2 cOctN;
    UnpackVisGeom(rtInputU0.Load(int3(pixel, 0)), centerZ, cOctN);
    if (centerZ <= 0.0)
    {
        rtOutA[pixel] = 0.0;
        rtOutB[pixel] = 0.0;
        return;
    }

    float3 centerN = DecodeOctNormal(cOctN);
    float varMetric = max(1e-4, varValid.x * varValid.x);

    float invSigmaZ = 1.0 / max(0.03, centerZ * 0.02);
    float invSigmaDiffL = 1.0 / max(0.08, 4.0 * varMetric);
    float invSigmaSpecL = 1.0 / max(0.05, (0.6 + 4.0 * rough) * varMetric);
    bool blurSpec = rough > 0.075;

    static const int2 OffsAxial4[4] = {
        int2(-2, 0), int2(2, 0), int2(0, -2), int2(0, 2)
    };
    static const int2 OffsDiag4[4] = {
        int2(-2, -2), int2(2, -2), int2(-2, 2), int2(2, 2)
    };
    bool diagPhase = ((rtFlags.x & 1u) != 0u);
    float tapKw = diagPhase ? 0.14 : 0.18;

    float cKw = 0.36;
    float3 sumD = cDiff * cKw;
    float3 sumS = cSpec * cKw;
    float wDSum = cKw;
    float wSSum = cKw;
    float cDiffLum = Luminance(cDiff);
    float cSpecLum = Luminance(cSpec);

    [unroll] for (uint tap = 0u; tap < 4u; ++tap)
    {
        int2 q = pixel + (diagPhase ? OffsDiag4[tap] : OffsAxial4[tap]);
        if (any(q < 0) || any(q >= extent)) continue;
        if (rtInputC.Load(int3(q, 0)).w < 0.5) continue;

        float qZ;
        float2 qOctN;
        UnpackVisGeom(rtInputU0.Load(int3(q, 0)), qZ, qOctN);
        if (qZ <= 0.0) continue;
        float dz = abs(qZ - centerZ) * invSigmaZ;
        if (dz > 3.5) continue;

        float cosN = saturate(dot(centerN, DecodeOctNormal(qOctN)));
        if (cosN < 0.72) continue;

        float kBase = tapKw * exp(-0.5 * dz * dz);
        float c2 = cosN * cosN;
        float c4 = c2 * c2;
        float c16 = c4 * c4;

        float3 qDiff = rtInputA.Load(int3(q, 0)).rgb;
        float wD = kBase * c16 * exp(-abs(Luminance(qDiff) - cDiffLum) * invSigmaDiffL);
        sumD += qDiff * wD;
        wDSum += wD;

        if (blurSpec)
        {
            float3 qSpec = rtInputB.Load(int3(q, 0)).rgb;
            float wS = kBase * lerp(c16 * c16, c16, saturate(rough))
                * exp(-abs(Luminance(qSpec) - cSpecLum) * invSigmaSpecL);
            sumS += qSpec * wS;
            wSSum += wS;
        }
    }

    rtOutA[pixel] = float4(sumD / max(1e-6, wDSum), 1.0);
    rtOutB[pixel] = float4(blurSpec ? (sumS / max(1e-6, wSSum)) : cSpec, 1.0);
}

#endif // !SE_RT_COMPOSITE_ONLY

// ============================================================================
// 全屏联合双边升采样与物理能量守恒 HDR 合成阶段
// ============================================================================

float4 VSComposite(uint vertexId : SV_VertexID) : SV_POSITION
{
    float2 uv = float2((vertexId << 1) & 2, vertexId & 2);
    return float4(uv * float2(2.0, -2.0) + float2(-1.0, 1.0), 0.0, 1.0);
}

float4 PSComposite(float4 position : SV_POSITION) : SV_Target
{
    int2 pixel = int2(position.xy);
    float4 baseHdr = sourceHdr.Load(int3(pixel, 0));
    float depth = sceneDepth.Load(int3(pixel, 0));
    if (depth >= 1.0) return baseHdr;

    float3 matAlbedo;
    float metal, rough;
    if (!UnpackSceneMaterial(sceneMaterial.Load(int3(pixel, 0)), matAlbedo, metal, rough))
        return baseHdr;

    float3 viewPos = ViewPosAt(FullUv(pixel), depth);
    float viewDist = max(1e-4, -viewPos.z);
    float3 worldPos = WorldPosFromView(viewPos);
    float3 worldNormal = DecodeOctNormal(sceneNormal.Load(int3(pixel, 0)));
    float3 cameraWorld = mul(rtWorldFromView, float4(0.0, 0.0, 0.0, 1.0)).xyz;
    float3 viewDir = SafeUnit(cameraWorld - worldPos, worldNormal);
    float ndv = saturate(dot(worldNormal, viewDir));

    int2 halfExtent = int2(rtHalfViewport.xy);
    float2 halfRatio = rtHalfViewport.xy * rtViewport.zw;
    int2 fullScale = max(int2(1, 1), int2(round(rtViewport.xy * rtHalfViewport.zw)));
    uint phase = ((rtExtraFlags.y & 1u) != 0u) ? ((rtExtraFlags.y >> 2u) & 3u) : (rtFlags.x & 3u);
    int2 sub = int2(int(phase & 1u), int((phase >> 1u) & 1u)) * (fullScale.x >= 4 ? 2 : 1);
    float2 halfCoord = float2(pixel - sub) * halfRatio;
    int2 baseHalf = int2(floor(halfCoord));

    float3 upsampledSpec = 0.0;
    float3 upsampledGi = 0.0;
    float wSpecTotal = 0.0;
    float wGiTotal = 0.0;
    float bestScore = 1e9;
    float3 bestGi = 0.0;
    float3 bestSpec = 0.0;
    bool hasValidTap = false;
    float sigmaZ = max(0.03, viewDist * 0.02);

    // 紧致 2x2 包围双边升采样 + 最近几何回退（4 tap 替代 16 tap，零 pow() SFU 停顿，边缘更锐利）
    [unroll] for (int oy = 0; oy <= 1; ++oy)
    {
        [unroll] for (int ox = 0; ox <= 1; ++ox)
        {
            int2 hc = clamp(baseHalf + int2(ox, oy), int2(0, 0), halfExtent - 1);
            float4 sSpec = rtInputA.Load(int3(hc, 0));
            if (sSpec.w <= 0.0) continue;
            float3 sGi = rtInputB.Load(int3(hc, 0)).rgb;

            int2 qFull = min(hc * fullScale + sub, int2(rtViewport.xy) - 1);
            float3 qN = DecodeOctNormal(sceneNormal.Load(int3(qFull, 0)));
            float cosN = saturate(dot(worldNormal, qN));
            float dz = abs(sSpec.w - viewDist) / sigmaZ;
            float score = dz + (1.0 - cosN) * 8.0;
            if (score < bestScore)
            {
                bestScore = score;
                bestGi = sGi;
                bestSpec = sSpec.rgb;
                hasValidTap = true;
            }
            if (cosN < 0.72) continue;

            float2 dxy = (float2(qFull) - float2(pixel)) * halfRatio;
            float wSpatial = exp2(-0.93775178 * dot(dxy, dxy) - 0.72134752 * dz * dz);
            float c2 = cosN * cosN;
            float c4 = c2 * c2;
            float c12 = c4 * c4 * c4;
            float c16 = c4 * c4;
            c16 = c16 * c16;
            float c48 = (c16 * c16) * c16;
            float wG = wSpatial * c12;
            float wS = wSpatial * lerp(c48, c12, saturate(rough));

            upsampledGi += sGi * wG;
            wGiTotal += wG;
            upsampledSpec += sSpec.rgb * wS;
            wSpecTotal += wS;
        }
    }

    float3 result = baseHdr.rgb;
    float3 f0 = lerp(float3(0.04, 0.04, 0.04), matAlbedo, metal);

    if (rtIndirectFlags.y != 0u && rtStrengths.w > 0.0 && metal < 1.0 && (wGiTotal > 1e-5 || hasValidTap))
    {
        float3 giIrradiance = (wGiTotal > 1e-5) ? (upsampledGi / wGiTotal) : bestGi;
        float3 diffuseBrdf = (1.0 - metal) * matAlbedo * (1.0 - f0);
        result += rtStrengths.w * giIrradiance * diffuseBrdf;
    }

    if (rtIndirectFlags.x != 0u && rtStrengths.z > 0.0 && rough <= rtTracingParams.w && (wSpecTotal > 1e-5 || hasValidTap))
    {
        float3 specRad = (wSpecTotal > 1e-5) ? (upsampledSpec / wSpecTotal) : bestSpec;
        float2 ab = environmentBrdf.SampleLevel(linearClampSampler, float2(ndv, rough), 0.0).rg;
        float om = 1.0 - ndv;
        float om2 = om * om;
        float3 specBrdf = (rtSkyZenith.w > 0.0) ? (f0 * ab.x + ab.y) : (f0 + (1.0 - f0) * (om2 * om2 * om));
        float roughFade = 1.0 - smoothstep(rtTracingParams.w * 0.75, rtTracingParams.w, rough);
        result += rtStrengths.z * roughFade * specRad * specBrdf;
    }

    return float4(clamp(result, 0.0, 65504.0), baseHdr.a);
}
