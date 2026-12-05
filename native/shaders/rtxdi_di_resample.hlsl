// 官方 NVIDIA RTXDI ReSTIR DI 时空重采样计算着色器（HLSL -> DXC SPIR-V 1.6）。
// 直接引入锁定版本 native/third_party/rtxdi/Include/Rtxdi 官方头文件，
// 使用官方 RTXDI_DIReservoir / RTXDI_StreamSample / RTXDI_CombineDIReservoirs /
// RTXDI_FinalizeResampling / RTXDI_StoreDIReservoir / RTXDI_LoadDIReservoir。
#include "Rtxdi/DI/ReSTIRDIParameters.h"

struct EmissiveLightData {
    float4 posAndArea;
    float4 normalAndMat;
    float4 radianceAndPower;
};

struct RtxdiPassUniforms {
    RTXDI_ReservoirBufferParameters reservoirParams;
    uint width;
    uint height;
    uint lightCount;
    uint frameIndex;
    uint prevBufferIndex;
    uint currBufferIndex;
    uint initialCandidates;
    uint enableTemporalReuse;
};

[[vk::binding(0, 0)]] RWStructuredBuffer<RTXDI_PackedDIReservoir> g_LightReservoirs;
[[vk::binding(1, 0)]] StructuredBuffer<EmissiveLightData> g_EmissiveLights;
[[vk::binding(2, 0)]] ConstantBuffer<RtxdiPassUniforms> g_Params;

#define RTXDI_LIGHT_RESERVOIR_BUFFER g_LightReservoirs
#include "Rtxdi/DI/ReservoirStorage.hlsli"

uint pcgHash(inout uint state) {
    state = state * 747796405u + 2891336453u;
    uint word = ((state >> ((state >> 28u) + 4u)) ^ state) * 277803737u;
    return (word >> 22u) ^ word;
}

float rand01(inout uint state) {
    return float(pcgHash(state)) * (1.0 / 4294967296.0);
}

// 针对像素对应着色点估算目标 PDF（考虑距离衰减与光源辐射功率）
float evalLightTargetPdf(float3 surfPos, float3 surfN, EmissiveLightData L) {
    float3 toL = L.posAndArea.xyz - surfPos;
    float dist2 = max(dot(toL, toL), 0.25);
    float3 lDir = toL * rsqrt(dist2);
    float nDotL = max(dot(surfN, lDir), 0.0);
    float lum = dot(L.radianceAndPower.xyz, float3(0.2126, 0.7152, 0.0722));
    return (lum * max(L.posAndArea.w, 0.01) * nDotL) / dist2;
}

[numthreads(8, 8, 1)]
void main(uint3 dtid : SV_DispatchThreadID) {
    uint2 pix = dtid.xy;
    if (pix.x >= g_Params.width || pix.y >= g_Params.height) return;

    uint rng = (pix.x * 1973u + pix.y * 9277u + (g_Params.frameIndex + 1u) * 26699u) | 1u;

    // 规范化测试平面着色点（在正式帧图中替换为 G-Buffer 重建的真实首命中世界位置与法线）
    float3 surfPos = float3(
        (float(pix.x) / max(float(g_Params.width), 1.0) - 0.5) * 16.0,
        0.0,
        (float(pix.y) / max(float(g_Params.height), 1.0) - 0.5) * 16.0);
    float3 surfN = float3(0.0, 1.0, 0.0);

    RTXDI_DIReservoir reservoir = RTXDI_EmptyDIReservoir();
    uint lightCount = g_Params.lightCount;
    if (lightCount > 0u) {
        uint numCand = max(g_Params.initialCandidates, 1u);
        float invSourcePdf = float(lightCount);
        for (uint c = 0u; c < numCand; ++c) {
            uint lIdx = pcgHash(rng) % lightCount;
            EmissiveLightData L = g_EmissiveLights[lIdx];
            float targetPdf = evalLightTargetPdf(surfPos, surfN, L);
            float2 uv = float2(rand01(rng), rand01(rng));
            RTXDI_StreamSample(reservoir, lIdx, uv, rand01(rng), targetPdf, invSourcePdf);
        }
        RTXDI_FinalizeResampling(reservoir, 1.0, max(reservoir.M, 1.0));

        // 官方 ReSTIR DI 时域重用（合并上一帧同一像素的 Reservoir 并限制最大历史 M）
        if (g_Params.enableTemporalReuse != 0u && g_Params.frameIndex > 0u) {
            RTXDI_DIReservoir prevRes = RTXDI_LoadDIReservoir(
                g_Params.reservoirParams, pix, g_Params.prevBufferIndex);
            if (RTXDI_IsValidDIReservoir(prevRes)) {
                prevRes.M = min(prevRes.M, 20.0);
                uint prevLightIdx = RTXDI_GetDIReservoirLightIndex(prevRes);
                if (prevLightIdx < lightCount) {
                    float prevTargetPdf = evalLightTargetPdf(surfPos, surfN, g_EmissiveLights[prevLightIdx]);
                    // 合并当前帧与历史帧 Reservoir（公式 4 & 6）
                    RTXDI_DIReservoir combined = RTXDI_EmptyDIReservoir();
                    RTXDI_CombineDIReservoirs(combined, reservoir, 0.5, reservoir.targetPdf);
                    RTXDI_CombineDIReservoirs(combined, prevRes, rand01(rng), prevTargetPdf);
                    RTXDI_FinalizeResampling(combined, 1.0, max(combined.M, 1.0));
                    reservoir = combined;
                }
            }
        }
    }

    RTXDI_StoreDIReservoir(reservoir, g_Params.reservoirParams, pix, g_Params.currBufferIndex);
}
