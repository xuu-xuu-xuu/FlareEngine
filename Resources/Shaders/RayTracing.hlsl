// FlareEngine DXR 1.1 混合硬件光线追踪着色器（内联 RayQuery + SVGF 时空联合降噪 + 物理能量守恒合成）。
// 包含两个独立阶段：
//   1. 不透明前可见性阶段：硬件光追方向光软阴影 + 硬件光追环境光遮蔽 (RTAO) -> 时域累积 -> À-Trous 小波滤波 -> RG16F 可见性图。
//   2. 不透明后间接光阶段：GGX VNDF 重要性采样反射 + 余弦半球单次弹射漫反射 GI（支持屏外几何重心插值与二次阴影光线）-> 时空降噪 -> 全分辨率双边升采样合成。

struct RTInstanceData
{
    float4 worldRow0;
    float4 worldRow1;
    float4 worldRow2;
    float4 normalRow0;
    float4 normalRow1;
    float4 normalRow2;
    float4 baseColor;      // rgb=线性基色乘子, a=不透明度
    float4 materialParams; // x=金属度, y=粗糙度, z=无光照自发光(0/1), w=双面(0/1)
    uint4 meshMeta;        // x=网格描述符槽(0..63 或 0xFFFFFFFF), y=顶点步长字节, z=索引数, w=存在有效反照率贴图(0/1)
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

RWTexture2D<float4> rtOutA : register(u0, space0);
RWTexture2D<float4> rtOutB : register(u1, space0);
RWTexture2D<float4> rtOutC : register(u2, space0);
RWTexture2D<float2> rtVisibilityOut : register(u3, space0);
RWByteAddressBuffer rtRadianceCache : register(u4, space0);
RWTexture2D<uint> rtOutU0 : register(u5, space0);
RWTexture2D<uint> rtOutU1 : register(u6, space0);

ByteAddressBuffer rtMeshVertices[64] : register(t0, space1);
Buffer<uint> rtMeshIndices[64] : register(t0, space2);
Texture2D<float4> rtMeshAlbedo[64] : register(t0, space3);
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

#ifndef SE_RT_COMPOSITE_ONLY

bool TraceAnyHitShadow(float3 origin, float3 direction, float maxDist)
{
    RayDesc ray;
    ray.Origin = origin;
    ray.Direction = direction;
    ray.TMin = 0.002;
    ray.TMax = maxDist;

    RayQuery<RAY_FLAG_ACCEPT_FIRST_HIT_AND_END_SEARCH | RAY_FLAG_FORCE_OPAQUE | RAY_FLAG_SKIP_PROCEDURAL_PRIMITIVES> q;
    q.TraceRayInline(sceneTlas, RAY_FLAG_NONE, 0xFF, ray);
    q.Proceed();
    return q.CommittedStatus() == COMMITTED_TRIANGLE_HIT;
}

// 世界空间多弹射哈希辐射缓存（65536 槽 × 16B = 1 MiB，常驻 L2 缓存，零浮点原子依赖）。
static const uint RadianceCacheMask = 65535u;

void ComputeRadianceCacheKey(float3 worldPos, float3 normal, float viewDist, out uint slot, out uint tag)
{
    float lod = clamp(floor(log2(max(1.0, viewDist * 0.15))), 0.0, 5.0);
    float cellSize = 0.35 * exp2(lod);
    int3 cell = int3(floor(worldPos / cellSize));
    int2 nb = int2(floor((EncodeOctNormal(normal) * 0.5 + 0.5) * 3.99));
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

float3 QueryRadianceCache(float3 worldPos, float3 normal, float viewDist)
{
    uint slot, tag;
    ComputeRadianceCacheKey(worldPos, normal, viewDist, slot, tag);
    uint4 entry = rtRadianceCache.Load4(slot * 16u);
    uint count = entry.z >> 16;
    uint age = rtExtraFlags.w - entry.w;
    if (entry.x != tag || count == 0u || ((rtExtraFlags.y & 2u) == 0u && age > 120u))
        return float3(0.0, 0.0, 0.0);
    float3 cached = float3(
        f16tof32(entry.y & 0xFFFFu),
        f16tof32(entry.y >> 16),
        f16tof32(entry.z & 0xFFFFu));
    return clamp(cached, 0.0, 32.0);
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
        float alpha = (age > 12u || oldCount == 0u) ? 0.5 : max(0.08, 1.0 / float(min(oldCount + 1u, 16u)));
        val = lerp(oldVal, val, alpha);
        newCount = min(oldCount + 1u, 255u);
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

    RayQuery<RAY_FLAG_FORCE_OPAQUE | RAY_FLAG_SKIP_PROCEDURAL_PRIMITIVES> q;
    q.TraceRayInline(sceneTlas, RAY_FLAG_NONE, 0xFF, ray);
    q.Proceed();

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

    uint slot = inst.meshMeta.x;
    uint stride = inst.meshMeta.y;
    uint primIdx = q.CommittedPrimitiveIndex();
    if (slot < 64u && stride >= 32u && (primIdx * 3u + 2u) < inst.meshMeta.z)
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

        if (inst.meshMeta.w != 0u)
        {
            float2 uv0 = asfloat(rtMeshVertices[NonUniformResourceIndex(slot)].Load2(i0 * stride + 24u));
            float2 uv1 = asfloat(rtMeshVertices[NonUniformResourceIndex(slot)].Load2(i1 * stride + 24u));
            float2 uv2 = asfloat(rtMeshVertices[NonUniformResourceIndex(slot)].Load2(i2 * stride + 24u));
            float2 hitUv = b0 * uv0 + b1 * uv1 + b2 * uv2;
            float3 sampledTex = rtMeshAlbedo[NonUniformResourceIndex(slot)].SampleLevel(linearWrapSampler, hitUv, 1.5).rgb;
            hitAlbedo *= sampledTex;
        }
    }
    outHitNormal = hitNormal;

    if (inst.materialParams.z > 0.5)
    {
        return float4(min(max(hitAlbedo, 0.0), 64.0), 1.0);
    }

    float metal = saturate(inst.materialParams.x);
    float rough = clamp(inst.materialParams.y, 0.05, 1.0);
    float3 diffuseAlbedo = hitAlbedo * (1.0 - metal);
    float3 f0 = lerp(float3(0.04, 0.04, 0.04), hitAlbedo, metal);
    float3 cachedBounce = QueryRadianceCache(hitWorldPos, hitNormal, hitT);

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
                    if (allowCacheUpdate && (rtExtraFlags.y & 2u) == 0u)
                        UpdateRadianceCache(hitWorldPos, hitNormal, hitT, combined);
                    return float4(min(combined, 64.0), 1.0);
                }
            }
        }
    }

    float3 radiance = diffuseAlbedo * (EvaluateEnvironmentOrSky(hitNormal, 0.85) * 0.45 + cachedBounce * 0.75);
    if (metal > 0.02)
    {
        float3 reflDir = reflect(rayDir, hitNormal);
        radiance += f0 * EvaluateEnvironmentOrSky(reflDir, rough) * (1.0 - rough * 0.5);
    }

    // RIS（重采样重要性采样）：在太阳 + 普通点光 + 局部聚光/点光中按未遮挡贡献权重随机抽 1 盏灯打真实阴影光线，根治局部光穿墙。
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
    if (allowCacheUpdate && (rtExtraFlags.y & 2u) == 0u)
    {
        UpdateRadianceCache(hitWorldPos, hitNormal, hitT, clampedRad);
    }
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

        RayQuery<RAY_FLAG_ACCEPT_FIRST_HIT_AND_END_SEARCH | RAY_FLAG_FORCE_OPAQUE | RAY_FLAG_SKIP_PROCEDURAL_PRIMITIVES> qAo;
        qAo.TraceRayInline(sceneTlas, RAY_FLAG_NONE, 0xFF, aoRay);
        qAo.Proceed();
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

            RayQuery<RAY_FLAG_ACCEPT_FIRST_HIT_AND_END_SEARCH | RAY_FLAG_FORCE_OPAQUE | RAY_FLAG_SKIP_PROCEDURAL_PRIMITIVES> qSh;
            qSh.TraceRayInline(sceneTlas, RAY_FLAG_NONE, 0xFF, shRay);
            qSh.Proceed();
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
    float depth = sceneDepth.Load(int3(fullPixel, 0));
    float3 viewPos = ViewPosAt(FullUv(fullPixel), depth);
    float3 worldPos = WorldPosFromView(viewPos);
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
        float4 prevClip = mul(rtPreviousClipFromWorld, float4(worldPos, 1.0));
        if (prevClip.w > 1e-6)
        {
            float2 prevUv = prevClip.xy / prevClip.w * float2(0.5, -0.5) + 0.5;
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
                float depthTol = max(0.05, viewDist * 0.05);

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
        rtOutC[halfPixel] = float4(2.0, 2.0, 2.0, 2.0);
        rtVisibilityOut[halfPixel] = float2(rtTracingParams.y, rtTracingParams.y);
        return;
    }

    float4 mat = sceneMaterial.Load(int3(fullPixel, 0));
    if (mat.a < 0.0)
    {
        rtOutA[halfPixel] = 0.0;
        rtOutB[halfPixel] = 0.0;
        rtOutC[halfPixel] = float4(2.0, 2.0, 2.0, 2.0);
        rtVisibilityOut[halfPixel] = float2(rtTracingParams.y, rtTracingParams.y);
        return;
    }

    uint code = uint(round(max(0.0, mat.a)));
    float rough = max(0.045, (code % 32u) / 31.0);
    float3 viewPos = ViewPosAt(FullUv(fullPixel), depth);
    float viewDist = max(1e-4, -viewPos.z);
    float3 worldPos = WorldPosFromView(viewPos);
    float3 worldNormal = DecodeOctNormal(sceneNormal.Load(int3(fullPixel, 0)));
    float3 cameraWorld = mul(rtWorldFromView, float4(0.0, 0.0, 0.0, 1.0)).xyz;
    float3 viewDir = SafeUnit(cameraWorld - worldPos, worldNormal);
    float3 rayOrigin = worldPos + worldNormal * max(rtTracingParams.z, viewDist * 0.0015);

    bool sparseUpdate = ((uint(halfPixel.x) & 3u) == (rtFlags.x & 3u))
        && ((uint(halfPixel.y) & 3u) == ((rtFlags.x >> 2u) & 3u));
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
        float4 tracedGi = EvaluateSceneRay(rayOrigin, giDir, rtTracingParams.y * 0.5, 0.75, true, uRis.y, sparseUpdate, giHitT, giHitN);
        // 仅当命中附近表面时计入额外反弹漫反射，避免与已有天空/IBL 环境漫反射重复叠加。
        float3 bounceIrradiance = tracedGi.w > 0.5 ? tracedGi.rgb : float3(0.0, 0.0, 0.0);
        giOut = float4(min(max(bounceIrradiance, 0.0), 32.0), viewDist);
        if (tracedGi.w > 0.5)
            giHitOct = EncodeOctNormal(giHitN);
    }

    rtOutA[halfPixel] = specOut;
    rtOutB[halfPixel] = giOut;
    rtOutC[halfPixel] = float4(giHitOct, specHitOct);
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
    float4 selfRes = rtInputC.Load(int3(halfPixel, 0));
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

            float4 resJ = rtInputC.Load(int3(q, 0));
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
        float matAI = sceneMaterial.Load(int3(fullPxI, 0)).a;
        uint codeI = matAI >= 0.0 ? uint(round(matAI)) : 16u;
        float roughI = max(0.045, float(codeI % 32u) / 31.0);
        if (rtIndirectFlags.x == 0u || matAI < 0.0 || roughI < 0.065 || roughI > rtTracingParams.w)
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

        static const float SpecRingMul[4] = { 0.55, 0.85, 1.15, 1.45 };
        float baseSpecR = clamp(roughI * 18.0, 1.35, 6.0) * radJitter;

        int validSpecNbrs = 0;
        float selfMisSum = 0.0;
        float3 nbrSpecSum = 0.0;
        float nbrWSum = 0.0;

        [unroll] for (int k = 0; k < 4; ++k)
        {
            float ang = theta0 + 1.0472 + float(k) * (Pi * 0.5 + 0.37);
            float r = baseSpecR * SpecRingMul[k];
            int2 q = halfPixel + int2(round(float2(cos(ang), sin(ang)) * r));
            if (any(q < 0) || any(q >= extent) || all(q == halfPixel)) continue;

            float4 qSpec = rtInputA.Load(int3(q, 0));
            float zJ = qSpec.w;
            if (zJ <= 0.0 || abs(zJ - zI) > max(0.12, 0.22 * zI)) continue;

            int2 fullPxJ = HalfToFullPixel(q, rtFlags.x);
            float dJ = sceneDepth.Load(int3(fullPxJ, 0));
            if (dJ >= 1.0) continue;
            float matAJ = sceneMaterial.Load(int3(fullPxJ, 0)).a;
            if (matAJ < 0.0) continue;
            float roughJ = max(0.045, float(uint(round(matAJ)) % 32u) / 31.0);
            if (abs(roughI - roughJ) > 0.08) continue;

            float3 nJ = DecodeOctNormal(sceneNormal.Load(int3(fullPxJ, 0)));
            if (dot(nI, nJ) < 0.92) continue;

            float3 xJ = WorldPosFromView(ViewPosAt(FullUv(fullPxJ), dJ));
            if (abs(dot(nI, xJ - xI)) > max(0.025, 0.02 * zI)) continue;

            float3 oJ = xJ + nJ * max(rtTracingParams.z, zJ * 0.0015);
            float3 vJ = SafeUnit(cameraWorld - xJ, nJ);
            float alphaJ = roughJ * roughJ;
            float3 dirJ = ReconstructSpecRayDir(q, rtFlags.x, vJ, nJ, roughJ);
            float4 resJ = rtInputC.Load(int3(q, 0));
            float hitTSpecJ = rtInputRgA.Load(int3(q, 0)).x;
            bool hasHitJ = (resJ.z <= 1.5 && hitTSpecJ > 0.004);

            float pI = 0.0, pJ = 0.0;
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
            float wPair = pI / max(pI + pJ, 1e-12);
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

[numthreads(8, 8, 1)]
void CSTemporalIndirect(uint3 dispatchId : SV_DispatchThreadID)
{
    int2 halfPixel = int2(dispatchId.xy);
    int2 extent = int2(rtPassParams.yz);
    if (any(halfPixel >= extent)) return;

    float4 currSpec = rtInputA.Load(int3(halfPixel, 0));
    float4 currGi = rtInputB.Load(int3(halfPixel, 0));
    float2 currHitT = rtInputRgA.Load(int3(halfPixel, 0));
    if (currSpec.w <= 0.0)
    {
        rtOutA[halfPixel] = 0.0;
        rtOutB[halfPixel] = 0.0;
        rtOutC[halfPixel] = 0.0;
        rtVisibilityOut[halfPixel] = float2(rtTracingParams.y, rtTracingParams.y);
        return;
    }

    int2 fullPixel = HalfToFullPixel(halfPixel, rtFlags.x);
    float depth = sceneDepth.Load(int3(fullPixel, 0));
    float3 viewPos = ViewPosAt(FullUv(fullPixel), depth);
    float3 worldPos = WorldPosFromView(viewPos);
    float2 currOctN = sceneNormal.Load(int3(fullPixel, 0));
    float3 currN = DecodeOctNormal(currOctN);
    float4 mat = sceneMaterial.Load(int3(fullPixel, 0));
    uint code = uint(round(max(0.0, mat.a)));
    float rough = max(0.045, (code % 32u) / 31.0);

    float3 specM1 = 0.0, specM2 = 0.0, giM1 = 0.0, giM2 = 0.0;
    float boxW = 0.0;
    float minCos3x3 = 1.0;
    float minSpecHit3x3 = max(currHitT.x, 0.005);
    [unroll] for (int dy = -1; dy <= 1; ++dy)
    {
        [unroll] for (int dx = -1; dx <= 1; ++dx)
        {
            int2 q = clamp(halfPixel + int2(dx, dy), int2(0, 0), extent - 1);
            float4 sS = rtInputA.Load(int3(q, 0));
            float4 sG = rtInputB.Load(int3(q, 0));
            if (sS.w <= 0.0 || abs(sS.w - currSpec.w) > max(0.08, currSpec.w * 0.06)) continue;
            float3 sSpecComp = CompressSpecHdr(sS.rgb);
            specM1 += sSpecComp;
            specM2 += sSpecComp * sSpecComp;
            giM1 += sG.rgb;
            giM2 += sG.rgb * sG.rgb;
            boxW += 1.0;
            if (dx != 0 || dy != 0)
            {
                int2 qFull = HalfToFullPixel(q, rtFlags.x);
                float3 qN = DecodeOctNormal(sceneNormal.Load(int3(qFull, 0)));
                minCos3x3 = min(minCos3x3, saturate(dot(currN, qN)));
            }
            float qSpecHit = rtInputRgA.Load(int3(q, 0)).x;
            if (qSpecHit > 0.004) minSpecHit3x3 = min(minSpecHit3x3, qSpecHit);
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
        if (prevClip.w > 1e-6)
        {
            prevUv = prevClip.xy / prevClip.w * float2(0.5, -0.5) + 0.5;
            if (all(prevUv >= 0.0) && all(prevUv < 1.0))
            {
                hasSurfUv = true;
                float2 prevTexel = prevUv * float2(extent) - prevSubOff;
                int2 baseTc = int2(floor(prevTexel));
                float2 f = frac(prevTexel);
                float depthTol = max(0.08, currSpec.w * 0.08);

                [unroll] for (int oy = 0; oy <= 1; ++oy)
                {
                    [unroll] for (int ox = 0; ox <= 1; ++ox)
                    {
                        float bw = (ox == 0 ? 1.0 - f.x : f.x) * (oy == 0 ? 1.0 - f.y : f.y);
                        if (bw < 1e-4) continue;
                        int2 tc = clamp(baseTc + int2(ox, oy), int2(0, 0), extent - 1);
                        float4 pSpec = rtInputC.Load(int3(tc, 0));
                        if (pSpec.w <= 0.0 || abs(pSpec.w - currSpec.w) > depthTol) continue;
                        float4 pMom = rtInputE.Load(int3(tc, 0));
                        float3 prevN = DecodeOctNormal(pMom.xy);
                        if (dot(currN, prevN) < 0.82) continue;
                        float4 pGi = rtInputD.Load(int3(tc, 0));
                        float2 pHit = rtInputRgB.Load(int3(tc, 0));
                        hSpecSum += pSpec.rgb * bw;
                        hGiSum += pGi.rgb * bw;
                        hHitSum += pHit * bw;
                        hVarSum += max(0.0, pMom.w) * bw;
                        hLenSum += max(1.0, pMom.z) * bw;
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
                            float3 prevNV = DecodeOctNormal(rtInputE.Load(int3(tcV, 0)).xy);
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
    rtOutC[halfPixel] = float4(currOctN, histLen, max(1e-4, varEst));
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
    float4 mat = sceneMaterial.Load(int3(fullPixel, 0));
    uint code = uint(round(max(0.0, mat.a)));
    float rough = max(0.045, (code % 32u) / 31.0);

    int stepSize = max(1, int(rtPassParams.x));
    float sigmaZ = max(0.04, centerSpec.w * 0.015 * float(stepSize));
    float varMetric = max(0.02, rtInputC.Load(int3(halfPixel, 0)).w);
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

    float4 material = sceneMaterial.Load(int3(pixel, 0));
    if (material.a < 0.0) return baseHdr;

    uint code = uint(round(max(0.0, material.a)));
    float metal = (code / 32u) / 31.0;
    float rough = max(0.045, (code % 32u) / 31.0);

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
    float3 f0 = lerp(float3(0.04, 0.04, 0.04), material.rgb, metal);

    if (rtIndirectFlags.y != 0u && rtStrengths.w > 0.0 && metal < 1.0 && (wGiTotal > 1e-5 || hasValidTap))
    {
        float3 giIrradiance = (wGiTotal > 1e-5) ? (upsampledGi / wGiTotal) : bestGi;
        float3 diffuseBrdf = (1.0 - metal) * material.rgb * (1.0 - f0);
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
