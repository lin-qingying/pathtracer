// 确定性光学介质与光传输物理引擎公共着色器头（optical_common.glsl）
// 包含：
// 1. 统一 24 绑定描述符布局与 320B 帧参数 UBO；
// 2. 无损共享指数 RGB9E5 编码与 16-bit 八面体法线编解码；
// 3. 三级 64-bit 稀疏光学砖块解析求交（16^3 -> 4^3 -> 1^3）与微 TLAS 混合求交；
// 4. 无栈前序 Skip-Pointer 层次光源树（LightBVH）确定性求积；
// 5. 无冲突 64-bit 有向表面光元（SurfacePatch, 48 B）读写与空气视线守卫双线性插值；
// 6. 物理材质（Lambert/GGX/Snell/Fresnel/Cauchy 色散/程序火焰/熔岩/双传送门/大气天空）。

#ifndef OPTICAL_COMMON_GLSL
#define OPTICAL_COMMON_GLSL

const float PI = 3.14159265359;
const float INV_PI = 0.31830988618;
const uint PATCH_CAPACITY = 524288u;
const uint PATCH_MASK = 524287u;
const uint MAX_ACTIVE_PATCHES = 65536u;
const uint WAVE_GRID_N = 256u;
const uint WAVE_GRID_MASK = 255u;
const float WAVE_CELL_M = 0.25;  // 256 x 0.25m = 64m x 64m 真实浅水波动与焦散物理域

struct RtVertex {
    vec4 posAndMat;     // xyz = pos, w = uintBits(materialId)
    vec4 normalAndFlg;  // xyz = normal, w = uintBits(geomFlags)
    vec4 uvTintPad;     // xy = uv, z = uintBits(tintRgba), w = reserved
};

layout(buffer_reference, std430, buffer_reference_align = 16) readonly buffer VertexRef {
    RtVertex verts[];
};

struct InstanceGeoMeta {
    uint64_t vertexDeviceAddress;
    uint vertexCount;
    uint flags;
    vec4 currToPrevRow0;
    vec4 currToPrevRow1;
    vec4 currToPrevRow2;
};

struct GpuMaterial {
    vec4 albedoRough;       // xyz = albedo, w = roughness
    vec4 emissiveMetal;     // xyz = emissive, w = metallic
    vec4 absorbIor;         // xyz = absorption, w = ior
    uvec4 modeFlagsTex;     // x = alphaMode(0=Opaque,1=Cutout,2=Trans), y = flags, z = texId, w = pad
};

struct EmissiveLight {
    vec4 posAndArea;        // xyz = center, w = area
    vec4 normalAndMat;      // xyz = normal, w = uintBits(materialId)
    vec4 radianceAndPower;  // xyz = radiance, w = power
};

// L2 常驻三维局部光源网格单元（64 B = 16 uint：count + 15 个确定性局部光源索引）
// 32 x 16 x 32 格 x 4m = 128m x 64m x 128m 围绕相机，总计仅 1.0 MiB（全驻留 RTX 3050 2MiB L2 缓存！）
const ivec3 LGRID_DIMS = ivec3(32, 16, 32);
struct LightGridCell {
    uint count;
    uint idx[15];
};

// 有向表面光元（严格 48 字节 = 3 x uvec4，524,288 槽 = 24.0 MiB）
// 数学契约：exitantCurr / exitantPrev 仅存反射出射辐射度 L_exit = (rho/PI)*(d + E_ind)，绝不含 0 跳自发光，杜绝双重计光！
struct SurfacePatch {
    uint keyLo;             // bit0=1 有效低 32 位；0=空槽；2=初始化锁态（零扩展 32-bit 原子无锁认领！）
    uint keyHi;             // 无冲突精确 64-bit 键高 32 位
    uint directIrrad;       // RGB9E5: 确定性 1 跳直接辐照度 d_i（太阳 + LightBVH）
    uint lobe0;             // RGB9E5: 切空间上半球象限 0 入射间接辐射度
    uint lobe1;             // RGB9E5: 象限 1
    uint lobe2;             // RGB9E5: 象限 2
    uint lobe3;             // RGB9E5: 象限 3
    uint exitantCurr;       // RGB9E5: 偶数轮/当前出射辐射度
    uint exitantPrev;       // RGB9E5: 奇数轮/上一轮出射辐射度（同步 Jacobi 乒乓零竞争）
    uint albedoAndFlags;    // RGB8(clamped <= 0.90) + u8 flags (bit0=priorityDirty, bits1..7=meta)
    float residualFp32;     // L1 算子残差 ||L_new - L_old||_1
    uint lastSeenFrame;     // 最近访问帧号
};

layout(set = 0, binding = 0) uniform OpticalFrameUniforms {
    vec4 camPosAndTanHalfFov;
    vec4 camRight;
    vec4 camUp;
    vec4 camForward;
    vec4 prevCamPosAndTan;
    vec4 prevCamRight;
    vec4 prevCamUp;
    vec4 prevCamForward;
    vec4 sunDirAndRadius;
    vec4 sunRadiance;          // xyz = sun linear rad, w = timeSec
    vec4 skyZenith;            // xyz = zenith, w = uintBits(featureFlags)
    vec4 skyHorizon;           // xyz = horizon, w = bloomScale
    uvec4 dimsAndFrame;        // x = W, y = H, z = frameIdx, w = maxBounces
    uvec4 counts;              // x = matCount, y = lightBvhNodeCount, z = orderedLightCount, w = weatherFlags
    vec4 lightningPosAndPower; // xyz = boltPos, w = intensity
    vec4 waveOriginAndIor;     // xy = waveOriginXZ, z = waterIor (default 1.3333), w = airIor (default 1.0)
    uvec4 solverParams;        // x = editEventCount, y = sweepParity(0/1), z = sweepIdx, w = solverFlags(bit0=isEdit,bit1=reset,bit2=noSkyFill)
    vec4 waveImpulse0;         // xyz = playerPos, w = speed
    vec4 waveImpulse1;         // xyz = entityPos, w = speed
    uvec4 froxelAndPatch;      // x = froxelW, y = froxelH, z = froxelD, w = patchCapacity
} ubo;

layout(set = 0, binding = 1) uniform accelerationStructureEXT uTlas;
layout(set = 0, binding = 2, std430) readonly buffer InstanceMetaBuffer { InstanceGeoMeta instanceMetas[]; };
layout(set = 0, binding = 3, std430) readonly buffer MaterialBuffer     { GpuMaterial materials[]; };
layout(set = 0, binding = 4) uniform sampler2D uTextureAtlas;
layout(set = 0, binding = 5, std430) readonly buffer TextureRectBuffer  { vec4 textureRects[]; };

layout(set = 0, binding = 6, std430) readonly buffer SecDirBuffer       { uvec2 secDir[]; };
layout(set = 0, binding = 7, std430) readonly buffer SecMaskBuffer      { uint64_t secMasks[]; };
layout(set = 0, binding = 8, std430) readonly buffer SecVoxelBuffer     { uint secVoxels[]; };
layout(set = 0, binding = 9, std430) readonly buffer CubeModelBuffer    { uvec4 cubeModels[]; };

layout(set = 0, binding = 10, std430) buffer LightGridBuffer {
    ivec4 lightGridOriginAndPad;
    LightGridCell lightGridCells[16384];
};
layout(set = 0, binding = 11, std430) readonly buffer OrderedLightBuffer { EmissiveLight orderedLights[]; };
layout(set = 0, binding = 12, std430) readonly buffer EditEventBuffer    { ivec4 editEvents[]; };

layout(set = 0, binding = 13, std430) buffer SurfacePatchBuffer         { SurfacePatch patches[]; };
layout(set = 0, binding = 14, std430) buffer ActivePatchQueueBuffer {
    uint activePatchCount;
    uint residualFixedSum;
    uint maxResidualBits;
    uint activePad0;
    uint activePatchSlots[];
};
layout(set = 0, binding = 15, std430) buffer ScreenQueueBuffer {
    uint penumbraCount;
    uint specCount;
    uint screenQPad0;
    uint screenQPad1;
    uint screenQueues[];  // [0 .. maxPix-1] penumbra, [maxPix .. 2*maxPix-1] spec/dielectric wavefront
};
layout(set = 0, binding = 16, std430) buffer WaterWaveBuffer {
    vec2 waveStateA[65536];     // x = h_curr, y = h_prev (ping-pong)
    vec2 waveStateB[65536];
    uint causticAccum[65536];   // fixed-point 16.16 焦散通量累积（每格单位入射通量=65536）
    float waterLevelY[65536];   // 该格水面世界 Y 高度（< -1e5 表示非水面）
};

layout(set = 0, binding = 17, rgba32f)  uniform image2D uPrimaryHitA;
layout(set = 0, binding = 18, rgba32ui) uniform uimage2D uPrimaryHitB;
layout(set = 0, binding = 19, rgba16f)  uniform image2D uPrimaryAlbedoRough;
layout(set = 0, binding = 20, rgba16f)  uniform image2D uPrimaryShadingN;
layout(set = 0, binding = 21, rgba16f)  uniform image2D uHdrColor;
layout(set = 0, binding = 22, rgba16f)  uniform image2D uSkyHalfImg;
layout(set = 0, binding = 23, rgba16f)  uniform image3D uFroxelGrid;
layout(set = 0, binding = 24, std430) readonly buffer SubQuadBuffer   { uvec4 subQuads[]; };
layout(set = 0, binding = 25, std430) readonly buffer BiomeTintBuffer { uvec4 biomeTints[]; };
layout(set = 0, binding = 26, r32ui)    uniform uimage2D uSolarTileImg;

// ---- 1. RGB9E5 无符号高动态编码（零负值振铃，[0, 65408]） ----
uint packRGB9E5(vec3 rgb) {
    vec3 c = clamp(rgb, vec3(0.0), vec3(65408.0));
    float maxC = max(c.r, max(c.g, c.b));
    if (maxC < 1e-7) return 0u;
    int expShared = max(-15, int(floor(log2(maxC))) + 1);
    expShared = clamp(expShared, -15, 16);
    float denom = exp2(float(expShared - 9));
    int maxM = int(floor(maxC / denom + 0.5));
    if (maxM == 512 && expShared < 16) {
        expShared += 1;
        denom *= 2.0;
    }
    uint r = uint(clamp(int(floor(c.r / denom + 0.5)), 0, 511));
    uint g = uint(clamp(int(floor(c.g / denom + 0.5)), 0, 511));
    uint b = uint(clamp(int(floor(c.b / denom + 0.5)), 0, 511));
    uint e = uint(expShared + 15);
    return r | (g << 9u) | (b << 18u) | (e << 27u);
}

vec3 unpackRGB9E5(uint p) {
    if (p == 0u) return vec3(0.0);
    int e = int(p >> 27u) - 15 - 9;
    float scale = exp2(float(e));
    return vec3(float(p & 511u), float((p >> 9u) & 511u), float((p >> 18u) & 511u)) * scale;
}

uint packOctNormal(vec3 n) {
    float l1 = abs(n.x) + abs(n.y) + abs(n.z);
    if (l1 < 1e-6) n = vec3(0.0, 1.0, 0.0);
    else n /= l1;
    vec2 oct = n.xy;
    if (n.z < 0.0) {
        oct = (1.0 - abs(oct.yx)) * vec2(oct.x >= 0.0 ? 1.0 : -1.0, oct.y >= 0.0 ? 1.0 : -1.0);
    }
    return packSnorm2x16(clamp(oct, vec2(-1.0), vec2(1.0)));
}

vec3 unpackOctNormal(uint u) {
    vec2 e = unpackSnorm2x16(u);
    vec3 n = vec3(e.xy, 1.0 - abs(e.x) - abs(e.y));
    if (n.z < 0.0) {
        n.xy = (1.0 - abs(n.yx)) * vec2(n.x >= 0.0 ? 1.0 : -1.0, n.y >= 0.0 ? 1.0 : -1.0);
    }
    return normalize(n);
}

void buildOrthonormalBasis(vec3 n, out vec3 t, out vec3 b) {
    vec3 up = abs(n.y) < 0.999 ? vec3(0.0, 1.0, 0.0) : vec3(1.0, 0.0, 0.0);
    t = normalize(cross(up, n));
    b = cross(n, t);
}

uint packFaceDir6(vec3 n) {
    vec3 a = abs(n);
    if (a.x >= a.y && a.x >= a.z) return (n.x >= 0.0) ? 0u : 1u;
    if (a.y >= a.x && a.y >= a.z) return (n.y >= 0.0) ? 2u : 3u;
    return (n.z >= 0.0) ? 4u : 5u;
}

vec3 faceDirToNormal(uint faceDir) {
    if (faceDir == 0u) return vec3( 1.0,  0.0,  0.0);
    if (faceDir == 1u) return vec3(-1.0,  0.0,  0.0);
    if (faceDir == 2u) return vec3( 0.0,  1.0,  0.0);
    if (faceDir == 3u) return vec3( 0.0, -1.0,  0.0);
    if (faceDir == 4u) return vec3( 0.0,  0.0,  1.0);
    return vec3( 0.0,  0.0, -1.0);
}

ivec3 faceDirToStep(uint faceDir) {
    if (faceDir == 0u) return ivec3( 1,  0,  0);
    if (faceDir == 1u) return ivec3(-1,  0,  0);
    if (faceDir == 2u) return ivec3( 0,  1,  0);
    if (faceDir == 3u) return ivec3( 0, -1,  0);
    if (faceDir == 4u) return ivec3( 0,  0,  1);
    return ivec3( 0,  0, -1);
}

// ---- 2. 材质与纹理读取 ----
GpuMaterial fetchMaterial(uint matId) {
    uint count = max(ubo.counts.x, 1u);
    return materials[(matId < count) ? matId : 0u];
}

vec4 sampleMaterialTexture(GpuMaterial mat, vec2 tileUv) {
    uint texId = mat.modeFlagsTex.z;
    if (texId == 0u) return vec4(1.0);
    uint rectCount = max(uint(textureRects.length()), 1u);
    vec4 rect = textureRects[min(texId, rectCount - 1u)];
    vec2 localUv = clamp(tileUv, vec2(0.001), vec2(0.999));
    return textureLod(uTextureAtlas, rect.xy + localUv * rect.zw, 0.0);
}

vec3 unpackSrgb8ToLinear(uint rgb) {
    vec3 s = vec3(float(rgb & 0xFFu), float((rgb >> 8u) & 0xFFu), float((rgb >> 16u) & 0xFFu)) * (1.0 / 255.0);
    return pow(clamp(s, vec3(0.0), vec3(1.0)), vec3(2.2));
}

vec3 sampleBiomeTintLinear(vec2 worldXZ, uint chan) {
    vec2 g = worldXZ * 0.25 - 0.5;
    ivec2 p0 = ivec2(floor(g));
    vec2 f = clamp(g - vec2(p0), vec2(0.0), vec2(1.0));
    int x0 = p0.x & 255, x1 = (p0.x + 1) & 255;
    int z0 = p0.y & 255, z1 = (p0.y + 1) & 255;
    uvec4 c00 = biomeTints[z0 * 256 + x0];
    uvec4 c10 = biomeTints[z0 * 256 + x1];
    uvec4 c01 = biomeTints[z1 * 256 + x0];
    uvec4 c11 = biomeTints[z1 * 256 + x1];
    uint v00 = (chan == 0u) ? c00.x : ((chan == 1u) ? c00.y : c00.z);
    uint v10 = (chan == 0u) ? c10.x : ((chan == 1u) ? c10.y : c10.z);
    uint v01 = (chan == 0u) ? c01.x : ((chan == 1u) ? c01.y : c01.z);
    uint v11 = (chan == 0u) ? c11.x : ((chan == 1u) ? c11.y : c11.z);
    vec3 l00 = unpackSrgb8ToLinear(v00), l10 = unpackSrgb8ToLinear(v10);
    vec3 l01 = unpackSrgb8ToLinear(v01), l11 = unpackSrgb8ToLinear(v11);
    return mix(mix(l00, l10, f.x), mix(l01, l11, f.x), f.y);
}

vec3 resolveAlbedo(GpuMaterial mat, vec3 hitPos, vec2 tileUv) {
    vec3 alb = mat.albedoRough.xyz;
    uint mFlags = mat.modeFlagsTex.y;
    if (mat.modeFlagsTex.z > 0u) {
        vec4 texel = sampleMaterialTexture(mat, tileUv);
        vec3 linTex = pow(clamp(texel.rgb, vec3(0.0), vec3(1.0)), vec3(2.2));
        if ((mFlags & 8192u) != 0u) {
            if (texel.a > 0.05) {
                alb *= linTex * sampleBiomeTintLinear(hitPos.xz, 0u);
            } else {
                alb *= linTex;
            }
            return clamp(alb, vec3(0.0), vec3(1.0));
        }
        alb *= linTex;
    } else if ((mFlags & 2u) != 0u) {
        float chk = mod(floor(hitPos.x * 2.0) + floor(hitPos.z * 2.0), 2.0);
        alb *= mix(0.82, 1.15, chk);
    }
    if ((mFlags & 1024u) != 0u) {
        alb *= sampleBiomeTintLinear(hitPos.xz, 0u);
    } else if ((mFlags & 2048u) != 0u) {
        alb *= sampleBiomeTintLinear(hitPos.xz, 1u);
    } else if ((mFlags & 4096u) != 0u) {
        alb *= sampleBiomeTintLinear(hitPos.xz, 2u);
    }
    return clamp(alb, vec3(0.0), vec3(1.0));
}

vec3 resolvePatchMeanAlbedo(GpuMaterial mat, vec3 hitPos) {
    uint packedMean = mat.modeFlagsTex.w;
    vec3 meanAlb = (packedMean != 0u)
        ? (vec3(float(packedMean & 0xFFu), float((packedMean >> 8u) & 0xFFu), float((packedMean >> 16u) & 0xFFu)) * (1.0 / 255.0))
        : clamp(mat.albedoRough.xyz, vec3(0.04), vec3(0.90));
    uint mFlags = mat.modeFlagsTex.y;
    if ((mFlags & 1024u) != 0u) {
        meanAlb *= sampleBiomeTintLinear(hitPos.xz, 0u);
    } else if ((mFlags & 2048u) != 0u) {
        meanAlb *= sampleBiomeTintLinear(hitPos.xz, 1u);
    } else if ((mFlags & 8192u) != 0u) {
        meanAlb *= mix(vec3(1.0), sampleBiomeTintLinear(hitPos.xz, 0u), 0.28);
    }
    return clamp(meanAlb * (1.0 - clamp(mat.emissiveMetal.w, 0.0, 1.0)), vec3(0.02), vec3(0.90));
}

// ---- 3. 噪声与确定性大气/云/火焰/熔岩/传送门 ----
float hash21(vec2 p) {
    p = fract(p * vec2(123.34, 456.21));
    p += dot(p, p + 45.32);
    return fract(p.x * p.y);
}

float hash31i(ivec3 p) {
    uvec3 q = uvec3(p) * uvec3(1597334677u, 3812015801u, 2798796415u);
    uint h = (q.x ^ q.y ^ q.z) * 1597334677u;
    h = (h ^ (h >> 16u)) * 2246822519u;
    return float(h) * (1.0 / 4294967296.0);
}

vec3 hash33i(ivec3 p) {
    uvec3 q = uvec3(p) * uvec3(1597334677u, 3812015801u, 2798796415u);
    q = (q.x ^ q.y ^ q.z) * uvec3(1597334677u, 3812015801u, 2798796415u);
    return vec3(q) * (1.0 / 4294967296.0);
}

float valueNoise2D(vec2 p) {
    vec2 i = floor(p);
    vec2 f = fract(p);
    f = f * f * (3.0 - 2.0 * f);
    return mix(mix(hash21(i), hash21(i + vec2(1.0, 0.0)), f.x),
               mix(hash21(i + vec2(0.0, 1.0)), hash21(i + vec2(1.0, 1.0)), f.x), f.y);
}

float noise3D(vec3 p) {
    ivec3 i = ivec3(floor(p));
    vec3 f = fract(p);
    vec3 u = f * f * f * (f * (f * 6.0 - 15.0) + 10.0);
    float nx00 = mix(hash31i(i + ivec3(0,0,0)), hash31i(i + ivec3(1,0,0)), u.x);
    float nx10 = mix(hash31i(i + ivec3(0,1,0)), hash31i(i + ivec3(1,1,0)), u.x);
    float nx01 = mix(hash31i(i + ivec3(0,0,1)), hash31i(i + ivec3(1,0,1)), u.x);
    float nx11 = mix(hash31i(i + ivec3(0,1,1)), hash31i(i + ivec3(1,1,1)), u.x);
    return mix(mix(nx00, nx10, u.y), mix(nx01, nx11, u.y), u.z);
}

float cloudFbm(vec2 p) {
    float v = 0.0;
    float a = 0.52;
    mat2 rot = mat2(0.80, 0.60, -0.60, 0.80);
    for (int i = 0; i < 4; ++i) {
        v += a * valueNoise2D(p);
        p = rot * p * 2.04 + vec2(17.1, 31.7);
        a *= 0.48;
    }
    return v;
}

float sampleCloudShadowFast(vec3 wp, float timeSec, float rainAmt) {
    const float R_E = 48000.0;
    vec2 relXZ = wp.xz - ubo.camPosAndTanHalfFov.xz;
    float alt = length(vec3(relXZ.x, R_E + wp.y, relXZ.y)) - R_E;
    float h = clamp((alt - 152.0) * (1.0 / 100.0), 0.0, 1.0);
    float heightProfile = smoothstep(0.0, mix(0.12, 0.07, rainAmt), h)
                        * smoothstep(1.0, mix(0.22, 0.54, rainAmt), h);
    if (heightProfile <= 0.001) return 0.0;
    vec2 wind = vec2(timeSec * 0.95, timeSec * 0.32);
    float macro = noise3D(vec3((wp.xz + wind) * 0.00115, timeSec * 0.0075));
    float covLo = mix(0.52 + h * 0.14, 0.30 + h * 0.08, rainAmt);
    float covHi = mix(0.72, 0.56, rainAmt);
    return smoothstep(covLo, covHi, macro) * heightProfile;
}

float evalCloudShadow(vec3 worldPos, vec3 sunDir, float timeSec, float rainAmt) {
    if (sunDir.y < 0.06 || rainAmt > 0.88) return 1.0;
    float tCloud = (196.0 - worldPos.y) / max(sunDir.y, 0.10);
    if (tCloud <= 0.0 || tCloud > 2600.0) return 1.0;
    vec3 cp = worldPos + sunDir * tCloud;
    float d = sampleCloudShadowFast(vec3(cp.x, 196.0, cp.z), timeSec, rainAmt);
    return 1.0 - d * 0.48 * (1.0 - rainAmt * 0.85);
}

// ---- 4. 稀疏 64-bit 光学砖块世界（OpticalBrickWorld）查询与解析 DDA ----
uint computeSecDirIdx(ivec3 sec) {
    return ((uint(sec.y) & 31u) * 64u + (uint(sec.z) & 63u)) * 64u + (uint(sec.x) & 63u);
}

uint packSecTag(ivec3 sec) {
    uint qx = uint(sec.x >> 6) & 0x3FFu;
    uint qy = uint(sec.y >> 5) & 0x3Fu;
    uint qz = uint(sec.z >> 6) & 0x3FFu;
    return qx | (qy << 10u) | (qz << 16u);
}

uint fetchBrickCubeModelId(ivec3 b) {
    ivec3 sec = b >> 4;
    uvec2 dir = secDir[computeSecDirIdx(sec)];
    uint mode = dir.x >> 30u;
    if (mode == 0u || (dir.x & 0x03FFFFFFu) != packSecTag(sec)) return 0u;
    if (mode == 1u) return dir.y;
    ivec3 l = b & 15;
    uint vIdx = uint(l.x + 16 * l.z + 256 * l.y);
    uint word = secVoxels[dir.y * 2048u + (vIdx >> 1u)];
    return (word >> ((vIdx & 1u) * 16u)) & 0xFFFFu;
}

bool isBrickOpaqueAt(ivec3 b) {
    ivec3 sec = b >> 4;
    uvec2 dir = secDir[computeSecDirIdx(sec)];
    uint mode = dir.x >> 30u;
    if (mode == 0u || (dir.x & 0x03FFFFFFu) != packSecTag(sec)) return false;
    if (mode == 1u) return true;
    ivec3 l = b & 15;
    uint mIdx = uint((l.x >> 2) + 4 * (l.z >> 2) + 16 * (l.y >> 2));
    uint fBit = uint((l.x & 3) + 4 * (l.z & 3) + 16 * (l.y & 3));
    uint64_t fine = secMasks[dir.y * 132u + 66u + mIdx];
    return ((fine >> fBit) & 1ul) != 0ul;
}

uint getCubeFaceMaterial(uvec4 cm, uint faceDir) {
    if (faceDir == 0u) return cm.x & 0xFFFFu;
    if (faceDir == 1u) return cm.x >> 16u;
    if (faceDir == 2u) return cm.y & 0xFFFFu;
    if (faceDir == 3u) return cm.y >> 16u;
    if (faceDir == 4u) return cm.z & 0xFFFFu;
    return cm.z >> 16u;
}

uint getCubeFaceUvCode(uvec4 cm, uint faceDir) {
    return (cm.w >> (14u + faceDir * 3u)) & 7u;
}

vec2 computeCubeFaceUvWithCode(vec3 localFrac, uint faceDir, uint uvCode) {
    float s, t;
    if (faceDir == 0u)      { s = 1.0 - localFrac.z; t = 1.0 - localFrac.y; }
    else if (faceDir == 1u) { s = localFrac.z;       t = 1.0 - localFrac.y; }
    else if (faceDir == 2u) { s = localFrac.x;       t = localFrac.z;       }
    else if (faceDir == 3u) { s = localFrac.x;       t = 1.0 - localFrac.z; }
    else if (faceDir == 4u) { s = localFrac.x;       t = 1.0 - localFrac.y; }
    else                    { s = 1.0 - localFrac.x; t = 1.0 - localFrac.y; }

    vec2 uv;
    if (uvCode == 0u)      uv = vec2(s,       t);
    else if (uvCode == 1u) uv = vec2(1.0 - t, s);
    else if (uvCode == 2u) uv = vec2(1.0 - s, 1.0 - t);
    else if (uvCode == 3u) uv = vec2(t,       1.0 - s);
    else if (uvCode == 4u) uv = vec2(1.0 - s, t);
    else if (uvCode == 5u) uv = vec2(t,       s);
    else if (uvCode == 6u) uv = vec2(s,       1.0 - t);
    else                   uv = vec2(1.0 - t, 1.0 - s);
    return clamp(uv, vec2(0.001), vec2(0.999));
}

vec2 computeCubeFaceUv(vec3 localFrac, uint faceDir) {
    return computeCubeFaceUvWithCode(localFrac, faceDir, 0u);
}

struct OpticalHit {
    vec3 position;
    vec3 geomNormal;
    vec2 uv;
    vec3 tintColor;
    uint materialId;
    uint faceDir6;
    float t;
    bool frontFace;
    bool isDynamic;
    bool isViewModel;
    bool isIntraCloudBolt;
    bool isBrickHit;
};

bool intersectSubQuadVoxel(ivec3 b, uvec4 cm, vec3 rayO, vec3 safeD, vec3 invD,
                           float tMin, float tMax, bool opaqueOnly, out OpticalHit outHit) {
    uint qOff = cm.x;
    uint qCnt = min(cm.y, 48u);
    float bestT = tMax;
    bool found = false;

    for (uint qi = 0u; qi < qCnt; ++qi) {
        uvec4 w0 = subQuads[(qOff + qi) * 2u + 0u];
        uvec4 w1 = subQuads[(qOff + qi) * 2u + 1u];
        uint meta = w0.w;
        uint faceDir = meta & 7u;
        uint aMode = (meta >> 3u) & 3u;
        if (opaqueOnly && aMode == 2u) continue;

        bool dblSided = true;  // 与 Vulkan BLAS TRIANGLE_FACING_CULL_DISABLE 严格对齐，彻底消除墙角 1.5cm tMin 跨越前表面导致的半砖/门缝漏光！
        int axis = int(faceDir >> 1u);
        float nSign = ((faceDir & 1u) == 0u) ? 1.0 : -1.0;
        float dirAxis = (axis == 0) ? safeD.x : ((axis == 1) ? safeD.y : safeD.z);

        vec2 pmA  = unpackHalf2x16(w0.x);
        vec2 mAmB = unpackHalf2x16(w0.y);
        vec2 mBU0 = unpackHalf2x16(w0.z);

        float bAxis   = float((axis == 0) ? b.x : ((axis == 1) ? b.y : b.z));
        float oAxis   = (axis == 0) ? rayO.x : ((axis == 1) ? rayO.y : rayO.z);
        float invAxis = (axis == 0) ? invD.x : ((axis == 1) ? invD.y : invD.z);
        float tQ = (bAxis + pmA.x - oAxis) * invAxis;
        if (tQ <= tMin || tQ >= bestT) continue;

        vec3 hp = rayO + safeD * tQ;
        vec3 lp = hp - vec3(b);
        float ca = (axis == 0) ? lp.y : lp.x;
        float cb = (axis == 2) ? lp.y : lp.z;
        if (ca < pmA.y - 2e-5 || ca > mAmB.x + 2e-5 || cb < mAmB.y - 2e-5 || cb > mBU0.x + 2e-5) {
            continue;
        }

        vec2 uv0Y_duA = unpackHalf2x16(w1.x);
        vec2 duAY_duB = unpackHalf2x16(w1.y);
        vec2 duBY_pad = unpackHalf2x16(w1.z);
        vec2 uv = vec2(mBU0.y, uv0Y_duA.x)
                + vec2(uv0Y_duA.y, duAY_duB.x) * (ca - pmA.y)
                + vec2(duAY_duB.y, duBY_pad.x) * (cb - mAmB.y);
        uint matId = meta >> 16u;

        if (aMode == 1u) {
            GpuMaterial m = fetchMaterial(matId);
            if (m.modeFlagsTex.z > 0u && sampleMaterialTexture(m, uv).a < 0.5) {
                continue;
            }
        }

        bestT = tQ;
        found = true;
        bool ff = (dirAxis * nSign < 0.0);
        vec3 rawN = faceDirToNormal(faceDir);
        outHit.t = tQ;
        outHit.position = hp;
        outHit.geomNormal = ff ? rawN : -rawN;
        outHit.faceDir6 = ff ? faceDir : (faceDir ^ 1u);
        outHit.uv = clamp(uv, vec2(0.001), vec2(0.999));
        uint tp = w1.w;
        if (tp == 0u || tp == 0xFFFFFFFFu) {
            outHit.tintColor = vec3(1.0);
        } else {
            vec3 srgbT = vec3(float(tp & 0xFFu), float((tp >> 8u) & 0xFFu), float((tp >> 16u) & 0xFFu)) * (1.0 / 255.0);
            outHit.tintColor = pow(srgbT, vec3(2.2));
        }
        outHit.materialId = matId;
        outHit.frontFace = ff;
        outHit.isDynamic = false;
        outHit.isViewModel = false;
        outHit.isIntraCloudBolt = false;
        outHit.isBrickHit = true;
    }
    return found;
}

// 严格单调 6 连通区域跨步器（同时服务 16^3 区块跨步与 4^3 宏块跨步）：
// 1. 步进轴强制整数跃迁至区域外侧邻格（regMax+1 或 regMin-1），从数学上 100% 杜绝浮点舍入导致的原地死循环；
// 2. 非步进轴严格单调钳制在 [当前 b .. 区域边界] 内，绝不因负方向 ULP 误差倒退回已离开的旧区块引起乒乓死循环，也绝不对角越界漏光！
void stepMonotoneBrickRegion(inout ivec3 b, ivec3 regMin, ivec3 regMax,
                             vec3 rayO, vec3 safeD, vec3 invD,
                             ivec3 stepPos, ivec3 stepSign,
                             inout float t, out int axis) {
    vec3 exitBnd = vec3(
        (stepPos.x != 0) ? (regMax.x + 1) : regMin.x,
        (stepPos.y != 0) ? (regMax.y + 1) : regMin.y,
        (stepPos.z != 0) ? (regMax.z + 1) : regMin.z);
    vec3 dt = (exitBnd - rayO) * invD;
    if (dt.x <= dt.y && dt.x <= dt.z) {
        t = max(t, dt.x);
        axis = 0;
        b.x = (stepPos.x != 0) ? (regMax.x + 1) : (regMin.x - 1);
        int cy = int(floor(rayO.y + safeD.y * t));
        int cz = int(floor(rayO.z + safeD.z * t));
        b.y = (stepSign.y > 0) ? clamp(cy, b.y, regMax.y) : clamp(cy, regMin.y, b.y);
        b.z = (stepSign.z > 0) ? clamp(cz, b.z, regMax.z) : clamp(cz, regMin.z, b.z);
    } else if (dt.y <= dt.z) {
        t = max(t, dt.y);
        axis = 1;
        b.y = (stepPos.y != 0) ? (regMax.y + 1) : (regMin.y - 1);
        int cx = int(floor(rayO.x + safeD.x * t));
        int cz = int(floor(rayO.z + safeD.z * t));
        b.x = (stepSign.x > 0) ? clamp(cx, b.x, regMax.x) : clamp(cx, regMin.x, b.x);
        b.z = (stepSign.z > 0) ? clamp(cz, b.z, regMax.z) : clamp(cz, regMin.z, b.z);
    } else {
        t = max(t, dt.z);
        axis = 2;
        b.z = (stepPos.z != 0) ? (regMax.z + 1) : (regMin.z - 1);
        int cx = int(floor(rayO.x + safeD.x * t));
        int cy = int(floor(rayO.y + safeD.y * t));
        b.x = (stepSign.x > 0) ? clamp(cx, b.x, regMax.x) : clamp(cx, regMin.x, b.x);
        b.y = (stepSign.y > 0) ? clamp(cy, b.y, regMax.y) : clamp(cy, regMin.y, b.y);
    }
}

// 三级 64-bit 稀疏光学砖块解析求交（16^3 -> 4^3 -> 1^3）：
// 1. 精确处理负世界坐标、空区块/空 4^3 宏块一步跨步；
// 2. 完整支持 Opaque 立方体、Cutout 树叶纹理镂空、同质透明玻璃内部面剔除与穿出背面（frontFace=false）！
bool traceBricksClosest(vec3 rayO, vec3 rayD, float tMin, float tMax, bool opaqueOnly, out OpticalHit hit) {
    vec3 safeD = vec3(
        abs(rayD.x) < 1e-6 ? (rayD.x >= 0.0 ? 1e-6 : -1e-6) : rayD.x,
        abs(rayD.y) < 1e-6 ? (rayD.y >= 0.0 ? 1e-6 : -1e-6) : rayD.y,
        abs(rayD.z) < 1e-6 ? (rayD.z >= 0.0 ? 1e-6 : -1e-6) : rayD.z);
    vec3 invD = 1.0 / safeD;
    ivec3 stepPos = ivec3(greaterThanEqual(safeD, vec3(0.0)));
    ivec3 stepSign = stepPos * 2 - 1;

    float t = tMin;
    int lastAxis = -1;
    uint startInsideCid = 0u;
    if (!opaqueOnly) {
        ivec3 b0 = ivec3(floor(rayO + safeD * max(tMin, 0.0005)));
        uint cid0 = fetchBrickCubeModelId(b0);
        if (cid0 != 0u && (((cubeModels[cid0].w >> 8u) & 7u) == 3u)) {
            startInsideCid = cid0;
        }
    }
    if (startInsideCid == 0u) {
        if (safeD.y > 1e-4) {
            if (rayO.y + safeD.y * t >= 320.0) return false;
            tMax = min(tMax, (320.0 - rayO.y) * invD.y);
        } else if (safeD.y < -1e-4) {
            if (rayO.y + safeD.y * t <= -64.0) return false;
            tMax = min(tMax, (-64.0 - rayO.y) * invD.y);
        }
        if (t >= tMax) return false;
    }

    ivec3 cachedSec = ivec3(0x7FFFFFFF);
    uvec2 cachedDir = uvec2(0u);
    bool cachedValid = false;
    uint64_t cachedMacro = 0ul;
    ivec3 b = ivec3(floor(rayO + safeD * max(t, 2e-4)));

    for (uint iter = 0u; iter < 320u; ++iter) {
        if (t >= tMax) return false;
        ivec3 sec = b >> 4;

        if (sec != cachedSec) {
            cachedSec = sec;
            cachedDir = secDir[computeSecDirIdx(sec)];
            uint m = cachedDir.x >> 30u;
            cachedValid = (m != 0u) && ((cachedDir.x & 0x03FFFFFFu) == packSecTag(sec));
            if (cachedValid && m == 2u) {
                cachedMacro = secMasks[cachedDir.y * 132u + (opaqueOnly ? 1u : 0u)];
            }
        }
        uvec2 dir = cachedDir;
        uint mode = dir.x >> 30u;
        bool validSec = cachedValid;

        if (!validSec) {
            if (startInsideCid != 0u) {
                // 从透明方块直接穿出进入空区块：在当前 t 触发背面离开命中
                uint outFace = (lastAxis == 0) ? (stepSign.x > 0 ? 0u : 1u)
                             : ((lastAxis == 1) ? (stepSign.y > 0 ? 2u : 3u) : (stepSign.z > 0 ? 4u : 5u));
                uvec4 cm = cubeModels[startInsideCid];
                hit.t = t;
                hit.position = rayO + safeD * t;
                hit.faceDir6 = outFace;
                hit.geomNormal = -faceDirToNormal(outFace);
                hit.uv = computeCubeFaceUvWithCode(fract(hit.position), outFace, getCubeFaceUvCode(cm, outFace));
                hit.tintColor = vec3(1.0);
                hit.materialId = getCubeFaceMaterial(cm, outFace);
                hit.frontFace = false;
                hit.isDynamic = false; hit.isViewModel = false; hit.isIntraCloudBolt = false; hit.isBrickHit = true;
                return true;
            }
            ivec3 sMin = sec << 4;
            stepMonotoneBrickRegion(b, sMin, sMin + ivec3(15), rayO, safeD, invD, stepPos, stepSign, t, lastAxis);
            continue;
        }

        if (mode == 1u) {
            uint cid = dir.y;
            if (cid != 0u) {
                uvec4 cm = cubeModels[cid];
                uint hitFace = (lastAxis == 0) ? (stepSign.x > 0 ? 1u : 0u)
                             : ((lastAxis == 1) ? (stepSign.y > 0 ? 3u : 2u)
                             : ((lastAxis == 2) ? (stepSign.z > 0 ? 5u : 4u) : packFaceDir6(-safeD)));
                vec3 hp = rayO + safeD * t;
                if (lastAxis == 0) hp.x = float(b.x + (stepSign.x < 0 ? 1 : 0));
                else if (lastAxis == 1) hp.y = float(b.y + (stepSign.y < 0 ? 1 : 0));
                else if (lastAxis == 2) hp.z = float(b.z + (stepSign.z < 0 ? 1 : 0));
                hit.t = t;
                hit.position = hp;
                hit.faceDir6 = hitFace;
                hit.geomNormal = faceDirToNormal(hitFace);
                hit.uv = computeCubeFaceUvWithCode(clamp(hp - vec3(b), vec3(0.0), vec3(1.0)), hitFace, getCubeFaceUvCode(cm, hitFace));
                hit.tintColor = vec3(1.0);
                hit.materialId = getCubeFaceMaterial(cm, hitFace);
                hit.frontFace = true;
                hit.isDynamic = false; hit.isViewModel = false; hit.isIntraCloudBolt = false; hit.isBrickHit = true;
                return true;
            }
        }

        uint slot = dir.y;
        ivec3 l = b & 15;
        uint mIdx = uint((l.x >> 2) + 4 * (l.z >> 2) + 16 * (l.y >> 2));
        uint64_t macro = cachedMacro;
        if (((macro >> mIdx) & 1ul) == 0ul) {
            if (startInsideCid != 0u) {
                uint outFace = (lastAxis == 0) ? (stepSign.x > 0 ? 0u : 1u)
                             : ((lastAxis == 1) ? (stepSign.y > 0 ? 2u : 3u) : (stepSign.z > 0 ? 4u : 5u));
                uvec4 cm = cubeModels[startInsideCid];
                hit.t = t; hit.position = rayO + safeD * t; hit.faceDir6 = outFace;
                hit.geomNormal = -faceDirToNormal(outFace);
                hit.uv = computeCubeFaceUvWithCode(fract(hit.position), outFace, getCubeFaceUvCode(cm, outFace));
                hit.tintColor = vec3(1.0); hit.materialId = getCubeFaceMaterial(cm, outFace);
                hit.frontFace = false; hit.isDynamic = false; hit.isViewModel = false; hit.isIntraCloudBolt = false; hit.isBrickHit = true;
                return true;
            }
            ivec3 mMin = b & ivec3(~3);
            stepMonotoneBrickRegion(b, mMin, mMin + ivec3(3), rayO, safeD, invD, stepPos, stepSign, t, lastAxis);
            continue;
        }

        uint64_t fine = secMasks[slot * 132u + 2u + mIdx];
        uint fBit = uint((l.x & 3) + 4 * (l.z & 3) + 16 * (l.y & 3));
        if (((fine >> fBit) & 1ul) != 0ul) {
            uint vIdx = uint(l.x + 16 * l.z + 256 * l.y);
            uint word = secVoxels[slot * 2048u + (vIdx >> 1u)];
            uint cid = (word >> ((vIdx & 1u) * 16u)) & 0xFFFFu;
            if (cid != 0u) {
                if (startInsideCid != 0u) {
                    if (cid == startInsideCid) {
                        vec3 exitBnd = vec3(b + stepPos);
                        vec3 dt = (exitBnd - rayO) * invD;
                        if (dt.x <= dt.y && dt.x <= dt.z) { t = max(t, dt.x); b.x += stepSign.x; lastAxis = 0; }
                        else if (dt.y <= dt.z)            { t = max(t, dt.y); b.y += stepSign.y; lastAxis = 1; }
                        else                              { t = max(t, dt.z); b.z += stepSign.z; lastAxis = 2; }
                        continue;
                    } else {
                        uint outFace = (lastAxis == 0) ? (stepSign.x > 0 ? 0u : 1u)
                                     : ((lastAxis == 1) ? (stepSign.y > 0 ? 2u : 3u) : (stepSign.z > 0 ? 4u : 5u));
                        uvec4 cmOut = cubeModels[startInsideCid];
                        hit.t = t; hit.position = rayO + safeD * t; hit.faceDir6 = outFace;
                        hit.geomNormal = -faceDirToNormal(outFace);
                        hit.uv = computeCubeFaceUvWithCode(fract(hit.position), outFace, getCubeFaceUvCode(cmOut, outFace));
                        hit.tintColor = vec3(1.0); hit.materialId = getCubeFaceMaterial(cmOut, outFace);
                        hit.frontFace = false; hit.isDynamic = false; hit.isViewModel = false; hit.isIntraCloudBolt = false; hit.isBrickHit = true;
                        return true;
                    }
                }
                uvec4 cm = cubeModels[cid];
                uint cKind = (cm.w >> 8u) & 7u;
                if (cKind == 4u) {
                    OpticalHit sqHit;
                    if (intersectSubQuadVoxel(b, cm, rayO, safeD, invD, tMin, tMax, opaqueOnly, sqHit)) {
                        hit = sqHit;
                        return true;
                    }
                } else if (!opaqueOnly || cKind == 1u) {
                    uint hitFace = (lastAxis == 0) ? (stepSign.x > 0 ? 1u : 0u)
                                 : ((lastAxis == 1) ? (stepSign.y > 0 ? 3u : 2u)
                                 : ((lastAxis == 2) ? (stepSign.z > 0 ? 5u : 4u) : packFaceDir6(-safeD)));
                    vec3 hp = rayO + safeD * t;
                    if (lastAxis == 0) hp.x = float(b.x + (stepSign.x < 0 ? 1 : 0));
                    else if (lastAxis == 1) hp.y = float(b.y + (stepSign.y < 0 ? 1 : 0));
                    else if (lastAxis == 2) hp.z = float(b.z + (stepSign.z < 0 ? 1 : 0));
                    vec2 uv = computeCubeFaceUvWithCode(clamp(hp - vec3(b), vec3(0.0), vec3(1.0)), hitFace, getCubeFaceUvCode(cm, hitFace));
                    uint matId = getCubeFaceMaterial(cm, hitFace);

                    bool confirmed = true;
                    if (!opaqueOnly && cKind == 2u) {
                        GpuMaterial m = fetchMaterial(matId);
                        if (m.modeFlagsTex.z > 0u) {
                            confirmed = (sampleMaterialTexture(m, uv).a >= 0.5);
                        }
                    }
                    if (confirmed) {
                        hit.t = t;
                        hit.position = hp;
                        hit.faceDir6 = hitFace;
                        hit.geomNormal = faceDirToNormal(hitFace);
                        hit.uv = uv;
                        hit.tintColor = vec3(1.0);
                        hit.materialId = matId;
                        hit.frontFace = true;
                        hit.isDynamic = false; hit.isViewModel = false; hit.isIntraCloudBolt = false; hit.isBrickHit = true;
                        return true;
                    }
                }
            }
        } else if (startInsideCid != 0u) {
            uint outFace = (lastAxis == 0) ? (stepSign.x > 0 ? 0u : 1u)
                         : ((lastAxis == 1) ? (stepSign.y > 0 ? 2u : 3u) : (stepSign.z > 0 ? 4u : 5u));
            uvec4 cmOut = cubeModels[startInsideCid];
            hit.t = t; hit.position = rayO + safeD * t; hit.faceDir6 = outFace;
            hit.geomNormal = -faceDirToNormal(outFace);
            hit.uv = computeCubeFaceUvWithCode(fract(hit.position), outFace, getCubeFaceUvCode(cmOut, outFace));
            hit.tintColor = vec3(1.0); hit.materialId = getCubeFaceMaterial(cmOut, outFace);
            hit.frontFace = false; hit.isDynamic = false; hit.isViewModel = false; hit.isIntraCloudBolt = false; hit.isBrickHit = true;
            return true;
        }

        // 严格 6 连通单轴步进（|Δb|_1 == 1），从拓扑上 100% 根除对角线墙棱/半砖屋檐缝隙穿透！
        vec3 exitBnd = vec3(b + stepPos);
        vec3 dt = (exitBnd - rayO) * invD;
        if (dt.x <= dt.y && dt.x <= dt.z) { t = max(t, dt.x); b.x += stepSign.x; lastAxis = 0; }
        else if (dt.y <= dt.z)            { t = max(t, dt.y); b.y += stepSign.y; lastAxis = 1; }
        else                              { t = max(t, dt.z); b.z += stepSign.z; lastAxis = 2; }
    }
    return false;
}

// 极速 64-bit 实心遮挡查询（带寄存器 Section 缓存 + 严格 6 连通单轴步进零对角漏光！）
float traceBricksOpaqueDist(vec3 rayO, vec3 rayD, float tMin, float tMax) {
    vec3 safeD = vec3(
        abs(rayD.x) < 1e-6 ? (rayD.x >= 0.0 ? 1e-6 : -1e-6) : rayD.x,
        abs(rayD.y) < 1e-6 ? (rayD.y >= 0.0 ? 1e-6 : -1e-6) : rayD.y,
        abs(rayD.z) < 1e-6 ? (rayD.z >= 0.0 ? 1e-6 : -1e-6) : rayD.z);
    vec3 invD = 1.0 / safeD;
    ivec3 stepPos = ivec3(greaterThanEqual(safeD, vec3(0.0)));
    ivec3 stepSign = stepPos * 2 - 1;
    float t = tMin;
    int lastAxis = -1;
    ivec3 cachedSec = ivec3(0x7FFFFFFF);
    uvec2 cachedDir = uvec2(0u);
    bool cachedValid = false;
    uint64_t cachedMacro = 0ul;
    ivec3 b = ivec3(floor(rayO + safeD * max(t, 2e-4)));
    for (uint iter = 0u; iter < 144u; ++iter) {
        if (t >= tMax) return -1.0;
        ivec3 sec = b >> 4;
        if (sec != cachedSec) {
            cachedSec = sec;
            cachedDir = secDir[computeSecDirIdx(sec)];
            uint mode = cachedDir.x >> 30u;
            cachedValid = (mode != 0u) && ((cachedDir.x & 0x03FFFFFFu) == packSecTag(sec));
            if (cachedValid && mode == 2u) {
                cachedMacro = secMasks[cachedDir.y * 132u + 0u];
            }
        }
        if (!cachedValid) {
            ivec3 sMin = sec << 4;
            stepMonotoneBrickRegion(b, sMin, sMin + ivec3(15), rayO, safeD, invD, stepPos, stepSign, t, lastAxis);
            continue;
        }
        if ((cachedDir.x >> 30u) == 1u) return t;
        uint slot = cachedDir.y;
        ivec3 l = b & 15;
        uint mIdx = uint((l.x >> 2) + 4 * (l.z >> 2) + 16 * (l.y >> 2));
        if (((cachedMacro >> mIdx) & 1ul) == 0ul) {
            ivec3 mMin = b & ivec3(~3);
            stepMonotoneBrickRegion(b, mMin, mMin + ivec3(3), rayO, safeD, invD, stepPos, stepSign, t, lastAxis);
            continue;
        }
        uint fBit = uint((l.x & 3) + 4 * (l.z & 3) + 16 * (l.y & 3));
        if (((secMasks[slot * 132u + 66u + mIdx] >> fBit) & 1ul) != 0ul) {
            return t;
        }
        if (((secMasks[slot * 132u + 2u + mIdx] >> fBit) & 1ul) != 0ul) {
            uint vIdx = uint(l.x + 16 * l.z + 256 * l.y);
            uint word = secVoxels[slot * 2048u + (vIdx >> 1u)];
            uint cid = (word >> ((vIdx & 1u) * 16u)) & 0xFFFFu;
            if (cid != 0u) {
                uvec4 cm = cubeModels[cid];
                uint cKind = (cm.w >> 8u) & 7u;
                if (cKind == 4u) {
                    OpticalHit sqHit;
                    if (intersectSubQuadVoxel(b, cm, rayO, safeD, invD, tMin, tMax, true, sqHit)) {
                        return sqHit.t;
                    }
                }
            }
        }
        vec3 dt = (vec3(b + stepPos) - rayO) * invD;
        if (dt.x <= dt.y && dt.x <= dt.z) { t = max(t, dt.x); b.x += stepSign.x; }
        else if (dt.y <= dt.z)            { t = max(t, dt.y); b.y += stepSign.y; }
        else                              { t = max(t, dt.z); b.z += stepSign.z; }
    }
    return -1.0;
}

// 极速垂直屋檐遮挡查询（用于雨滴/积水洼判定）
bool isSkyOpenVerticalBricks(vec3 origin) {
    return traceBricksOpaqueDist(origin, vec3(0.0, 1.0, 0.0), 0.12, 96.0) < 0.0;
}

// 电影级体素接触微 AO（纯 64-bit 砖块 L2 查表）
float evalBrickContactAO(vec3 hitPos, vec3 geomN) {
    vec3 p = hitPos + geomN * 0.05;
    ivec3 baseB = ivec3(floor(p));
    vec3 f = fract(p);
    float occ = 0.0;
    if (abs(geomN.y) > 0.5) {
        int sx = (f.x < 0.5) ? -1 : 1;
        int sz = (f.z < 0.5) ? -1 : 1;
        float wx = (f.x < 0.5) ? (1.0 - f.x * 2.0) : (f.x * 2.0 - 1.0);
        float wz = (f.z < 0.5) ? (1.0 - f.z * 2.0) : (f.z * 2.0 - 1.0);
        float ox = isBrickOpaqueAt(baseB + ivec3(sx, 0, 0)) ? 1.0 : 0.0;
        float oz = isBrickOpaqueAt(baseB + ivec3(0, 0, sz)) ? 1.0 : 0.0;
        float oc = isBrickOpaqueAt(baseB + ivec3(sx, 0, sz)) ? 1.0 : 0.0;
        occ = max(ox * wx * 0.55 + oz * wz * 0.55, oc * wx * wz * 0.72);
    } else if (abs(geomN.x) > 0.5) {
        int sy = (f.y < 0.5) ? -1 : 1;
        int sz = (f.z < 0.5) ? -1 : 1;
        float wy = (f.y < 0.5) ? (1.0 - f.y * 2.0) : (f.y * 2.0 - 1.0);
        float wz = (f.z < 0.5) ? (1.0 - f.z * 2.0) : (f.z * 2.0 - 1.0);
        float oy = isBrickOpaqueAt(baseB + ivec3(0, sy, 0)) ? 1.0 : 0.0;
        float oz = isBrickOpaqueAt(baseB + ivec3(0, 0, sz)) ? 1.0 : 0.0;
        float oc = isBrickOpaqueAt(baseB + ivec3(0, sy, sz)) ? 1.0 : 0.0;
        occ = max(oy * wy * 0.55 + oz * wz * 0.55, oc * wy * wz * 0.72);
    } else {
        int sx = (f.x < 0.5) ? -1 : 1;
        int sy = (f.y < 0.5) ? -1 : 1;
        float wx = (f.x < 0.5) ? (1.0 - f.x * 2.0) : (f.x * 2.0 - 1.0);
        float wy = (f.y < 0.5) ? (1.0 - f.y * 2.0) : (f.y * 2.0 - 1.0);
        float ox = isBrickOpaqueAt(baseB + ivec3(sx, 0, 0)) ? 1.0 : 0.0;
        float oy = isBrickOpaqueAt(baseB + ivec3(0, sy, 0)) ? 1.0 : 0.0;
        float oc = isBrickOpaqueAt(baseB + ivec3(sx, sy, 0)) ? 1.0 : 0.0;
        occ = max(ox * wx * 0.55 + oy * wy * 0.55, oc * wx * wy * 0.72);
    }
    return clamp(1.0 - occ * 0.34, 0.68, 1.0);
}

// 微 TLAS 求交（仅承载斜向植物 / Fluid / 骨骼实体 / 第一人称手部，tMax 已由砖块命中距离截断！）
bool traceMicroTlas(vec3 origin, vec3 dir, float tMin, float tMax, uint cullMask, bool forceOpaque, out OpticalHit hit) {
    rayQueryEXT rq;
    uint rFlags = forceOpaque ? gl_RayFlagsOpaqueEXT : gl_RayFlagsNoneEXT;
    rayQueryInitializeEXT(rq, uTlas, rFlags, cullMask, origin, tMin, dir, tMax);
    if (forceOpaque) {
        rayQueryProceedEXT(rq);
    } else {
        while (rayQueryProceedEXT(rq)) {
            if (rayQueryGetIntersectionTypeEXT(rq, false) == gl_RayQueryCandidateIntersectionTriangleEXT) {
                uint candInst = rayQueryGetIntersectionInstanceCustomIndexEXT(rq, false);
                uint candGeom = rayQueryGetIntersectionGeometryIndexEXT(rq, false);
                uint candPrim = rayQueryGetIntersectionPrimitiveIndexEXT(rq, false);
                InstanceGeoMeta meta = instanceMetas[candInst];
                uint triBase = (candGeom == 1u) ? (meta.flags >> 4u) : 0u;
                uint baseV = (triBase + candPrim) * 3u;
                VertexRef vref = VertexRef(meta.vertexDeviceAddress);
                uint matId = floatBitsToUint(vref.verts[baseV].posAndMat.w);
                GpuMaterial m = fetchMaterial(matId);
                if (m.modeFlagsTex.x == 1u) {
                    vec2 cb = rayQueryGetIntersectionBarycentricsEXT(rq, false);
                    float cw0 = 1.0 - cb.x - cb.y;
                    vec2 cuv = vref.verts[baseV + 0u].uvTintPad.xy * cw0
                             + vref.verts[baseV + 1u].uvTintPad.xy * cb.x
                             + vref.verts[baseV + 2u].uvTintPad.xy * cb.y;
                    if (m.modeFlagsTex.z > 0u) {
                        if (sampleMaterialTexture(m, cuv).a >= 0.5) rayQueryConfirmIntersectionEXT(rq);
                    } else {
                        vec2 f = fract(cuv);
                        if (f.x > 0.12 && f.x < 0.88 && f.y > 0.12 && f.y < 0.88) rayQueryConfirmIntersectionEXT(rq);
                    }
                } else {
                    rayQueryConfirmIntersectionEXT(rq);
                }
            }
        }
    }
    if (rayQueryGetIntersectionTypeEXT(rq, true) != gl_RayQueryCommittedIntersectionTriangleEXT) {
        return false;
    }
    uint instCustom = rayQueryGetIntersectionInstanceCustomIndexEXT(rq, true);
    uint geomIdx = rayQueryGetIntersectionGeometryIndexEXT(rq, true);
    uint primIdx = rayQueryGetIntersectionPrimitiveIndexEXT(rq, true);
    InstanceGeoMeta meta = instanceMetas[instCustom];
    VertexRef vref = VertexRef(meta.vertexDeviceAddress);
    uint triBase = (geomIdx == 1u) ? (meta.flags >> 4u) : 0u;
    uint baseV = (triBase + primIdx) * 3u;
    RtVertex v0 = vref.verts[baseV + 0u];
    RtVertex v1 = vref.verts[baseV + 1u];
    RtVertex v2 = vref.verts[baseV + 2u];
    vec2 bary = rayQueryGetIntersectionBarycentricsEXT(rq, true);
    float w0 = 1.0 - bary.x - bary.y;
    vec3 objPos = v0.posAndMat.xyz * w0 + v1.posAndMat.xyz * bary.x + v2.posAndMat.xyz * bary.y;
    vec3 objN = normalize(v0.normalAndFlg.xyz * w0 + v1.normalAndFlg.xyz * bary.x + v2.normalAndFlg.xyz * bary.y);
    mat4x3 objToWorld = rayQueryGetIntersectionObjectToWorldEXT(rq, true);
    hit.position = objToWorld * vec4(objPos, 1.0);
    vec3 rawN = normalize(mat3(objToWorld) * objN);
    hit.uv = v0.uvTintPad.xy * w0 + v1.uvTintPad.xy * bary.x + v2.uvTintPad.xy * bary.y;
    uint tintPacked = floatBitsToUint(v0.uvTintPad.z);
    if (tintPacked == 0u || tintPacked == 0xFFFFFFFFu) {
        hit.tintColor = vec3(1.0);
    } else {
        vec3 srgbTint = vec3(float(tintPacked & 0xFFu), float((tintPacked >> 8u) & 0xFFu), float((tintPacked >> 16u) & 0xFFu)) * (1.0 / 255.0);
        hit.tintColor = pow(srgbTint, vec3(2.2));
    }
    hit.materialId = floatBitsToUint(v0.posAndMat.w);
    hit.t = rayQueryGetIntersectionTEXT(rq, true);
    hit.frontFace = (dot(rawN, dir) < 0.0);
    hit.geomNormal = hit.frontFace ? rawN : -rawN;
    hit.faceDir6 = packFaceDir6(hit.geomNormal);
    hit.isDynamic = ((meta.flags & 2u) != 0u);
    hit.isViewModel = ((meta.flags & 4u) != 0u);
    hit.isIntraCloudBolt = ((tintPacked >> 24u) == 0xFEu);
    hit.isBrickHit = false;
    return true;
}

// 统一混合求交：先用 64-bit 稀疏光学砖块解析求交，再以 min(tMax, tBrick) 截断微 TLAS 精确求交！
bool traceHybridClosest(vec3 origin, vec3 dir, float tMin, float tMax, uint cullMask, bool opaqueOnly, out OpticalHit hit) {
    OpticalHit bHit;
    bool hasB = traceBricksClosest(origin, dir, tMin, tMax, opaqueOnly, bHit);
    float tLim = hasB ? bHit.t : tMax;
    OpticalHit mHit;
    bool hasM = traceMicroTlas(origin, dir, tMin, tLim, cullMask, opaqueOnly, mHit);
    if (hasM) { hit = mHit; return true; }
    if (hasB) { hit = bHit; return true; }
    return false;
}

// 纯 64-bit 稀疏光学砖块单趟透射率查询（0 RT-Core / 0 微 TLAS any-hit 停顿，专供局部 LightBVH 灯光与次级 GI 加速！）
// 完整保留实心墙/柱子/屋顶严密遮挡、镂空树叶 Alpha 测试、遮光玻璃阻断与染色玻璃彩色透射！
vec3 traceOpticalTransmittanceBricksOnly(vec3 origin, vec3 dir, float maxDist, bool coloredGlass) {
    if (maxDist <= 0.004) return vec3(1.0);
    vec3 safeD = vec3(
        abs(dir.x) < 1e-6 ? (dir.x >= 0.0 ? 1e-6 : -1e-6) : dir.x,
        abs(dir.y) < 1e-6 ? (dir.y >= 0.0 ? 1e-6 : -1e-6) : dir.y,
        abs(dir.z) < 1e-6 ? (dir.z >= 0.0 ? 1e-6 : -1e-6) : dir.z);
    vec3 invD = 1.0 / safeD;
    ivec3 stepPos = ivec3(greaterThanEqual(safeD, vec3(0.0)));
    ivec3 stepSign = stepPos * 2 - 1;

    vec3 trans = vec3(1.0);
    float t = 0.015;
    int lastAxis = -1;
    uint prevCid = 0u;
    ivec3 cachedSec = ivec3(0x7FFFFFFF);
    uvec2 cachedDir = uvec2(0u);
    bool cachedValid = false;
    uint64_t cachedMacroAct = 0ul;
    ivec3 b = ivec3(floor(origin + safeD * t));

    for (uint iter = 0u; iter < 128u; ++iter) {
        if (t >= maxDist) break;
        ivec3 sec = b >> 4;
        if (sec != cachedSec) {
            cachedSec = sec;
            cachedDir = secDir[computeSecDirIdx(sec)];
            uint m = cachedDir.x >> 30u;
            cachedValid = (m != 0u) && ((cachedDir.x & 0x03FFFFFFu) == packSecTag(sec));
            if (cachedValid && m == 2u) {
                cachedMacroAct = secMasks[cachedDir.y * 132u + 0u];
            }
        }
        if (!cachedValid) {
            prevCid = 0u;
            ivec3 sMin = sec << 4;
            stepMonotoneBrickRegion(b, sMin, sMin + ivec3(15), origin, safeD, invD, stepPos, stepSign, t, lastAxis);
            continue;
        }
        if ((cachedDir.x >> 30u) == 1u) return vec3(0.0);

        uint slot = cachedDir.y;
        ivec3 l = b & 15;
        uint mIdx = uint((l.x >> 2) + 4 * (l.z >> 2) + 16 * (l.y >> 2));
        if (((cachedMacroAct >> mIdx) & 1ul) == 0ul) {
            prevCid = 0u;
            ivec3 mMin = b & ivec3(~3);
            stepMonotoneBrickRegion(b, mMin, mMin + ivec3(3), origin, safeD, invD, stepPos, stepSign, t, lastAxis);
            continue;
        }

        uint fBit = uint((l.x & 3) + 4 * (l.z & 3) + 16 * (l.y & 3));
        if (((secMasks[slot * 132u + 66u + mIdx] >> fBit) & 1ul) != 0ul) {
            return vec3(0.0);
        }
        if (((secMasks[slot * 132u + 2u + mIdx] >> fBit) & 1ul) != 0ul) {
            uint vIdx = uint(l.x + 16 * l.z + 256 * l.y);
            uint word = secVoxels[slot * 2048u + (vIdx >> 1u)];
            uint cid = (word >> ((vIdx & 1u) * 16u)) & 0xFFFFu;
            if (cid != 0u && cid != prevCid) {
                uvec4 cm = cubeModels[cid];
                uint cKind = (cm.w >> 8u) & 7u;
                if (cKind == 4u) {
                    OpticalHit sqHit;
                    if (intersectSubQuadVoxel(b, cm, origin, safeD, invD, max(t - 1e-3, 0.012), maxDist, false, sqHit)) {
                        GpuMaterial sm = fetchMaterial(sqHit.materialId);
                        if (sm.modeFlagsTex.x != 2u || (sm.modeFlagsTex.y & 512u) != 0u) {
                            return vec3(0.0);
                        }
                        if (coloredGlass && (sm.modeFlagsTex.y & 128u) != 0u) {
                            vec3 dye = clamp(sm.albedoRough.xyz, vec3(0.04), vec3(1.0));
                            trans *= mix(dye, pow(dye, vec3(0.75)), 0.45) * 0.96;
                        } else {
                            trans *= clamp(sm.albedoRough.xyz * 0.94, vec3(0.15), vec3(0.98));
                        }
                        prevCid = cid;
                    }
                } else {
                    uint hitFace = (lastAxis == 0) ? (stepSign.x > 0 ? 1u : 0u)
                                 : ((lastAxis == 1) ? (stepSign.y > 0 ? 3u : 2u)
                                 : ((lastAxis == 2) ? (stepSign.z > 0 ? 5u : 4u) : packFaceDir6(-safeD)));
                    GpuMaterial m = fetchMaterial(getCubeFaceMaterial(cm, hitFace));
                    if (cKind == 1u) {
                        return vec3(0.0);
                    } else if (cKind == 2u) {
                        vec3 hp = origin + safeD * t;
                        vec2 uv = computeCubeFaceUvWithCode(clamp(hp - vec3(b), vec3(0.0), vec3(1.0)), hitFace, getCubeFaceUvCode(cm, hitFace));
                        if (m.modeFlagsTex.z == 0u || sampleMaterialTexture(m, uv).a >= 0.5) {
                            return vec3(0.0);
                        }
                    } else if (cKind == 3u) {
                        if ((m.modeFlagsTex.y & 512u) != 0u) return vec3(0.0);
                        if (coloredGlass && (m.modeFlagsTex.y & 128u) != 0u) {
                            vec3 dye = clamp(m.albedoRough.xyz, vec3(0.04), vec3(1.0));
                            trans *= mix(dye, pow(dye, vec3(0.75)), 0.45) * 0.96;
                        } else if ((m.modeFlagsTex.y & 256u) != 0u) {
                            trans *= clamp(mix(m.albedoRough.xyz, vec3(0.55), 0.25) * 0.82, vec3(0.10), vec3(0.92));
                        } else {
                            trans *= clamp(m.albedoRough.xyz * 0.94, vec3(0.15), vec3(0.98));
                        }
                        prevCid = cid;
                    }
                }
            }
        } else {
            prevCid = 0u;
        }
        vec3 dt = (vec3(b + stepPos) - origin) * invD;
        if (dt.x <= dt.y && dt.x <= dt.z) { t = max(t, dt.x); b.x += stepSign.x; lastAxis = 0; }
        else if (dt.y <= dt.z)            { t = max(t, dt.y); b.y += stepSign.y; lastAxis = 1; }
        else                              { t = max(t, dt.z); b.z += stepSign.z; lastAxis = 2; }
    }
    return trans;
}

// 统一单趟 64-bit 稀疏砖块 + 微 TLAS 确定性透射率查询（供太阳主阴影与半影使用）
vec3 traceOpticalTransmittance(vec3 origin, vec3 dir, float maxDist, bool coloredGlass) {
    vec3 trans = traceOpticalTransmittanceBricksOnly(origin, dir, maxDist, coloredGlass);
    if (dot(trans, vec3(1.0)) <= 1e-4) return vec3(0.0);

    vec3 o = origin;
    float remain = min(maxDist, 36.0);
    for (int step = 0; step < 2; ++step) {
        if (remain <= 0.004) break;
        OpticalHit h;
        if (!traceMicroTlas(o, dir, 0.004, remain, 0xFEu, !coloredGlass, h)) {
            return trans;
        }
        GpuMaterial m = fetchMaterial(h.materialId);
        if (m.modeFlagsTex.x == 2u) {
            if ((m.modeFlagsTex.y & 512u) != 0u) return vec3(0.0);
            if (coloredGlass && (m.modeFlagsTex.y & 128u) != 0u) {
                vec3 dye = clamp(m.albedoRough.xyz, vec3(0.04), vec3(1.0));
                trans *= mix(dye, pow(dye, vec3(0.75)), 0.45) * 0.96;
            } else {
                trans *= clamp(m.albedoRough.xyz * 0.94, vec3(0.15), vec3(0.98));
            }
            o = h.position + dir * 0.008;
            remain -= (h.t + 0.008);
            continue;
        }
        return vec3(0.0);
    }
    return trans;
}

// ---- 5. 物理 BRDF 与精确矢量 Snell-Fresnel ----
float ggxD(float nDotH, float alpha) {
    float a2 = alpha * alpha;
    float d = nDotH * nDotH * (a2 - 1.0) + 1.0;
    return a2 / max(PI * d * d, 1e-6);
}
float ggxG1(float nDotV, float alpha) {
    float a2 = alpha * alpha;
    return (2.0 * nDotV) / max(nDotV + sqrt(a2 + (1.0 - a2) * nDotV * nDotV), 1e-6);
}
vec3 fresnelSchlick(float cosTheta, vec3 f0) {
    float x = clamp(1.0 - cosTheta, 0.0, 1.0);
    float x2 = x * x;
    return f0 + (1.0 - f0) * (x2 * x2 * x);
}
float fresnelDielectric(float cosI, float etaI, float etaT) {
    cosI = clamp(cosI, 0.0, 1.0);
    float eta = etaI / max(etaT, 1e-4);
    float sinT2 = eta * eta * max(0.0, 1.0 - cosI * cosI);
    if (sinT2 >= 1.0) return 1.0;
    float cosT = sqrt(max(0.0, 1.0 - sinT2));
    float rPar = ((etaT * cosI) - (etaI * cosT)) / max((etaT * cosI) + (etaI * cosT), 1e-6);
    float rPerp = ((etaI * cosI) - (etaT * cosT)) / max((etaI * cosI) + (etaT * cosT), 1e-6);
    return 0.5 * (rPar * rPar + rPerp * rPerp);
}

vec3 evalBrdf(vec3 N, vec3 V, vec3 L, vec3 albedo, float roughness, float metallic) {
    float nDotL = max(dot(N, L), 0.0);
    float nDotV = max(dot(N, V), 1e-4);
    if (nDotL <= 0.0) return vec3(0.0);
    vec3 H = normalize(V + L);
    float nDotH = max(dot(N, H), 0.0);
    float vDotH = max(dot(V, H), 0.0);
    float alpha = max(roughness * roughness, 0.02);
    vec3 f0 = mix(vec3(0.04), albedo, metallic);
    vec3 F = fresnelSchlick(vDotH, f0);
    float D = ggxD(nDotH, alpha);
    float G = ggxG1(nDotV, alpha) * ggxG1(nDotL, alpha);
    vec3 spec = (D * G * F) / max(4.0 * nDotV * nDotL, 1e-5);
    vec3 diff = (vec3(1.0) - F) * (1.0 - metallic) * albedo * INV_PI;
    return diff + spec;
}

// ---- 6. 有向表面光元（SurfacePatch）无冲突 64-bit 哈希与零跨墙漏光插值 ----
// 关键不变量：沿法线轴永远保持 1m 精确平面坐标（不随 LOD 合并），仅沿切向 2 轴按 LOD 聚合！
ivec3 computePatchCoord(vec3 worldPos, uint faceDir, uint lod) {
    ivec3 b = ivec3(floor(worldPos - faceDirToNormal(faceDir) * 0.02));
    if (lod == 0u) return b;
    int sh = int(lod);
    if (faceDir <= 1u) return ivec3(b.x, b.y >> sh, b.z >> sh);
    if (faceDir <= 3u) return ivec3(b.x >> sh, b.y, b.z >> sh);
    return ivec3(b.x >> sh, b.y >> sh, b.z);
}

uint64_t packPatchKey(ivec3 p, uint faceDir, uint lod) {
    uint64_t ux = uint64_t(uint(p.x) & 0xFFFFFu);
    uint64_t uy = uint64_t(uint(p.y) & 0xFFFu);
    uint64_t uz = uint64_t(uint(p.z) & 0xFFFFFu);
    return 1ul | (ux << 1ul) | (uy << 21ul) | (uz << 33ul)
         | (uint64_t(faceDir & 7u) << 53ul) | (uint64_t(lod & 3u) << 56ul);
}

void unpackPatchKey(uint64_t k, out ivec3 p, out uint faceDir, out uint lod) {
    int sx = int((k >> 1ul) & 0xFFFFFul);
    if ((sx & 0x80000) != 0) sx |= int(0xFFF00000u);
    int sy = int((k >> 21ul) & 0xFFFul);
    if ((sy & 0x800) != 0) sy |= int(0xFFFFF000u);
    int sz = int((k >> 33ul) & 0xFFFFFul);
    if ((sz & 0x80000) != 0) sz |= int(0xFFF00000u);
    p = ivec3(sx, sy, sz);
    faceDir = uint((k >> 53ul) & 7ul);
    lod = uint((k >> 56ul) & 3ul);
}

vec3 patchCenterWorldWithFrac(ivec3 p, uint faceDir, uint lod, uint planeFrac6) {
    float span = float(1u << lod);
    float pf = (lod == 0u && planeFrac6 > 0u)
        ? (float(planeFrac6 - 1u) * (1.0 / 62.0))
        : (((faceDir & 1u) == 0u) ? 1.0 : 0.0);
    float midA = 0.5, midB = 0.5;
    if (lod == 0u) {
        uint cid = fetchBrickCubeModelId(p);
        if (cid != 0u && (((cubeModels[cid].w >> 8u) & 7u) == 4u)) {
            uint qOff = cubeModels[cid].x;
            uint qCnt = min(cubeModels[cid].y, 12u);
            for (uint qi = 0u; qi < qCnt; ++qi) {
                uvec4 w0 = subQuads[(qOff + qi) * 2u];
                if (((w0.w & 7u) >> 1u) == (faceDir >> 1u)) {
                    vec2 pmA = unpackHalf2x16(w0.x);
                    vec2 mAmB = unpackHalf2x16(w0.y);
                    vec2 mBU0 = unpackHalf2x16(w0.z);
                    midA = clamp(0.5 * (pmA.y + mAmB.x), 0.05, 0.95);
                    midB = clamp(0.5 * (mAmB.y + mBU0.x), 0.05, 0.95);
                    break;
                }
            }
        }
    }
    if (faceDir <= 1u) return vec3(float(p.x) + pf, (float(p.y) + midA) * span, (float(p.z) + midB) * span);
    if (faceDir <= 3u) return vec3((float(p.x) + midA) * span, float(p.y) + pf, (float(p.z) + midB) * span);
    return vec3((float(p.x) + midA) * span, (float(p.y) + midB) * span, float(p.z) + pf);
}

vec3 patchCenterWorld(ivec3 p, uint faceDir, uint lod) {
    return patchCenterWorldWithFrac(p, faceDir, lod, 0u);
}

uint encodePatchPlaneFrac6(vec3 worldPos, ivec3 pCoord, uint faceDir, uint lod) {
    if (lod > 0u) return 0u;
    float localC = (faceDir <= 1u) ? (worldPos.x - float(pCoord.x))
                 : ((faceDir <= 3u) ? (worldPos.y - float(pCoord.y)) : (worldPos.z - float(pCoord.z)));
    return 1u + uint(clamp(round(clamp(localC, 0.0, 1.0) * 62.0), 0.0, 62.0));
}

uint hashPatchKey(uint64_t k) {
    uint lo = uint(k);
    uint hi = uint(k >> 32ul);
    uint h = lo ^ (hi * 2654435761u);
    h ^= h >> 16u;
    h *= 0x7feb352du;
    h ^= h >> 15u;
    h *= 0x846ca68bu;
    h ^= h >> 16u;
    return h & PATCH_MASK;
}

uint choosePatchLod(vec3 worldPos) {
    float d = length(worldPos - ubo.camPosAndTanHalfFov.xyz);
    return (d < 48.0) ? 0u : ((d < 128.0) ? 1u : 2u);
}

uint64_t readPatchKey(uint slot) {
    uint lo = patches[slot].keyLo;
    if ((lo & 1u) == 0u) return 0ul;
    return uint64_t(lo) | (uint64_t(patches[slot].keyHi) << 32ul);
}

void invalidatePatchSlot(uint slot) {
    patches[slot].keyLo = 0u;
    patches[slot].keyHi = 0u;
}

// 查找已存在的 SurfacePatch 槽（4 路线性探测，严格无冲突键比对）
uint findPatchSlot(uint64_t key) {
    uint base = hashPatchKey(key);
    for (uint p = 0u; p < 4u; ++p) {
        uint slot = (base + p) & PATCH_MASK;
        uint lo = patches[slot].keyLo;
        if (lo == 0u) return 0xFFFFFFFFu;
        if (lo == uint(key) && patches[slot].keyHi == uint(key >> 32ul)) return slot;
    }
    return 0xFFFFFFFFu;
}

// 打包限制反照率 rho <= 0.90（严格保证 ||T||_inf <= 0.90 < 1 不动点收缩！）
uint packPatchAlbedoFlags(vec3 albedo, uint flags8) {
    vec3 clamped = clamp(albedo, vec3(0.0), vec3(0.90));
    uint r = uint(clamp(round(clamped.r * 255.0), 0.0, 230.0));
    uint g = uint(clamp(round(clamped.g * 255.0), 0.0, 230.0));
    uint b = uint(clamp(round(clamped.b * 255.0), 0.0, 230.0));
    return r | (g << 8u) | (b << 16u) | ((flags8 & 0xFFu) << 24u);
}

vec3 unpackPatchAlbedo(uint packed) {
    return vec3(float(packed & 0xFFu), float((packed >> 8u) & 0xFFu), float((packed >> 16u) & 0xFFu)) * (1.0 / 255.0);
}

// 插入或更新 SurfacePatch，并按需压入本帧活跃残差队列
uint touchOrInsertPatchEx(uint64_t key, vec3 albedo, uint planeFrac6, uint frameIdx, bool markPriority) {
    uint base = hashPatchKey(key);
    uint emptyOrOldest = 0xFFFFFFFFu;
    uint oldestAge = 0u;
    uint keyLoVal = uint(key);
    uint keyHiVal = uint(key >> 32ul);
    uint pfBits = (planeFrac6 & 63u) << 2u;
    for (uint p = 0u; p < 4u; ++p) {
        uint slot = (base + p) & PATCH_MASK;
        uint curLo = patches[slot].keyLo;
        if (curLo == keyLoVal && patches[slot].keyHi == keyHiVal) {
            patches[slot].lastSeenFrame = frameIdx;
            uint oldAf = patches[slot].albedoAndFlags;
            uint oldF = oldAf >> 24u;
            uint newF = (markPriority ? ((oldF & 3u) | 1u) : (oldF & 3u)) | ((pfBits != 0u) ? pfBits : (oldF & 0xFCu));
            patches[slot].albedoAndFlags = packPatchAlbedoFlags(albedo, newF);
            return slot;
        }
        if (curLo == 0u && emptyOrOldest == 0xFFFFFFFFu) {
            emptyOrOldest = slot;
            oldestAge = 0xFFFFFFFFu;
        } else if ((curLo & 1u) != 0u && oldestAge != 0xFFFFFFFFu) {
            uint age = (frameIdx >= patches[slot].lastSeenFrame) ? (frameIdx - patches[slot].lastSeenFrame) : 9999u;
            if (age > 90u && age > oldestAge) {
                oldestAge = age;
                emptyOrOldest = slot;
            }
        }
    }
    if (emptyOrOldest == 0xFFFFFFFFu) return 0xFFFFFFFFu;
    uint expectedLo = patches[emptyOrOldest].keyLo;
    if (expectedLo != 2u && atomicCompSwap(patches[emptyOrOldest].keyLo, expectedLo, 2u) == expectedLo) {
        patches[emptyOrOldest].keyHi = keyHiVal;
        patches[emptyOrOldest].directIrrad = 0u;
        patches[emptyOrOldest].lobe0 = 0u;
        patches[emptyOrOldest].lobe1 = 0u;
        patches[emptyOrOldest].lobe2 = 0u;
        patches[emptyOrOldest].lobe3 = 0u;
        patches[emptyOrOldest].exitantCurr = 0u;
        patches[emptyOrOldest].exitantPrev = 0u;
        patches[emptyOrOldest].albedoAndFlags = packPatchAlbedoFlags(albedo, 3u | pfBits);
        patches[emptyOrOldest].residualFp32 = 1.0;
        patches[emptyOrOldest].lastSeenFrame = frameIdx;
        memoryBarrierBuffer();
        patches[emptyOrOldest].keyLo = keyLoVal;
        uint frameCap = ((ubo.solverParams.w & 1u) != 0u) ? 16384u : 4096u;
        if (activePatchCount < frameCap) {
            uint qIdx = atomicAdd(activePatchCount, 1u);
            if (qIdx < frameCap) {
                activePatchSlots[qIdx] = emptyOrOldest;
            }
        }
        return emptyOrOldest;
    }
    return findPatchSlot(key);
}

uint touchOrInsertPatch(uint64_t key, vec3 albedo, uint frameIdx, bool markPriority) {
    return touchOrInsertPatchEx(key, albedo, 0u, frameIdx, markPriority);
}

// 按切空间 4 瓣与微浮雕法线读取表面光元入射间接辐照度（单槽）
vec3 evalPatchLobes(uint slot, vec3 geomN, vec3 shadingN) {
    vec3 T, B;
    buildOrthonormalBasis(geomN, T, B);
    const float invS2 = 0.70710678;
    vec3 w0 = geomN * invS2 + ( T + B) * 0.5;
    vec3 w1 = geomN * invS2 + (-T + B) * 0.5;
    vec3 w2 = geomN * invS2 + (-T - B) * 0.5;
    vec3 w3 = geomN * invS2 + ( T - B) * 0.5;
    float c0 = max(dot(shadingN, w0), 0.05);
    float c1 = max(dot(shadingN, w1), 0.05);
    float c2 = max(dot(shadingN, w2), 0.05);
    float c3 = max(dot(shadingN, w3), 0.05);
    float invSum = 1.0 / (c0 + c1 + c2 + c3);
    vec3 L0 = unpackRGB9E5(patches[slot].lobe0);
    vec3 L1 = unpackRGB9E5(patches[slot].lobe1);
    vec3 L2 = unpackRGB9E5(patches[slot].lobe2);
    vec3 L3 = unpackRGB9E5(patches[slot].lobe3);
    return (L0 * c0 + L1 * c1 + L2 * c2 + L3 * c3) * invSum;
}

// 纯基于真实入射光场方向性的金属/晶面光泽响应（0 平面镜几何倒影、0 次级反射射线，仅随真实光源与天光方向流转色泽！）
vec3 evalSurfaceDirectionalSheen(vec3 hitPos, vec3 geomN, vec3 shadingN, vec3 V, uint faceDir,
                                 vec3 alb, float rough, float metal) {
    if (metal < 0.05 && rough > 0.55) return vec3(0.0);
    uint lod = choosePatchLod(hitPos);
    ivec3 p = computePatchCoord(hitPos, faceDir, lod);
    uint slot = findPatchSlot(packPatchKey(p, faceDir, lod));
    if (slot == 0xFFFFFFFFu && lod > 0u) {
        slot = findPatchSlot(packPatchKey(computePatchCoord(hitPos, faceDir, 0u), faceDir, 0u));
    }
    if (slot == 0xFFFFFFFFu) return vec3(0.0);

    vec3 R = reflect(-V, shadingN);
    vec3 T, B;
    buildOrthonormalBasis(geomN, T, B);
    const float invS2 = 0.70710678;
    vec3 w0 = geomN * invS2 + ( T + B) * 0.5;
    vec3 w1 = geomN * invS2 + (-T + B) * 0.5;
    vec3 w2 = geomN * invS2 + (-T - B) * 0.5;
    vec3 w3 = geomN * invS2 + ( T - B) * 0.5;

    float sharpness = mix(5.5, 1.2, clamp(rough, 0.15, 0.85));
    float k0 = pow(max(dot(R, w0), 0.05), sharpness);
    float k1 = pow(max(dot(R, w1), 0.05), sharpness);
    float k2 = pow(max(dot(R, w2), 0.05), sharpness);
    float k3 = pow(max(dot(R, w3), 0.05), sharpness);
    vec3 dirRad = (unpackRGB9E5(patches[slot].lobe0) * k0
                 + unpackRGB9E5(patches[slot].lobe1) * k1
                 + unpackRGB9E5(patches[slot].lobe2) * k2
                 + unpackRGB9E5(patches[slot].lobe3) * k3) / max(k0 + k1 + k2 + k3, 1e-4);

    vec3 f0 = mix(vec3(0.04), alb, metal);
    vec3 F = fresnelSchlick(max(dot(shadingN, V), 0.0), f0);
    float glossAtten = (1.0 - rough * 0.72) * mix(0.32, 0.88, metal);
    return F * dirRad * glossAtten;
}

// 空气视线守卫切向双线性表面光场读取：
// 严格禁止跨越 1 格实心墙/隔断墙插值，保证密闭暗室与薄墙两侧零漏光！
vec3 readSurfaceIndirectIrradiance(vec3 hitPos, vec3 geomN, vec3 shadingN, uint faceDir) {
    uint lod = choosePatchLod(hitPos);
    if (lod > 0u) {
        ivec3 p = computePatchCoord(hitPos, faceDir, lod);
        uint s = findPatchSlot(packPatchKey(p, faceDir, lod));
        if (s != 0xFFFFFFFFu) return evalPatchLobes(s, geomN, shadingN);
        // 回退 LOD 0（若处于过渡边界）
        ivec3 p0 = computePatchCoord(hitPos, faceDir, 0u);
        uint s0 = findPatchSlot(packPatchKey(p0, faceDir, 0u));
        return (s0 != 0xFFFFFFFFu) ? evalPatchLobes(s0, geomN, shadingN) : vec3(0.0);
    }

    ivec3 bSelf = computePatchCoord(hitPos, faceDir, 0u);
    ivec3 nStep = faceDirToStep(faceDir);
    ivec3 airSelf = bSelf + nStep;

    // 切向双线性邻域坐标与分数权重
    ivec3 tAxisA, tAxisB;
    vec2 fracAB;
    vec3 localP = hitPos - vec3(bSelf);
    if (faceDir <= 1u) {
        tAxisA = ivec3(0, 1, 0); tAxisB = ivec3(0, 0, 1);
        fracAB = clamp(localP.yz, vec2(0.0), vec2(1.0));
    } else if (faceDir <= 3u) {
        tAxisA = ivec3(1, 0, 0); tAxisB = ivec3(0, 0, 1);
        fracAB = clamp(localP.xz, vec2(0.0), vec2(1.0));
    } else {
        tAxisA = ivec3(1, 0, 0); tAxisB = ivec3(0, 1, 0);
        fracAB = clamp(localP.xy, vec2(0.0), vec2(1.0));
    }
    int dA = (fracAB.x >= 0.5) ? 1 : -1;
    int dB = (fracAB.y >= 0.5) ? 1 : -1;
    float wA = abs(fracAB.x - 0.5);
    float wB = abs(fracAB.y - 0.5);

    ivec3 offs[4] = ivec3[4](ivec3(0), tAxisA * dA, tAxisB * dB, tAxisA * dA + tAxisB * dB);
    float wts[4]  = float[4]((1.0 - wA) * (1.0 - wB), wA * (1.0 - wB), (1.0 - wA) * wB, wA * wB);

    vec3 acc = vec3(0.0);
    float wSum = 0.0;
    vec3 pSelfAir = hitPos + geomN * 0.03;
    bool selfHasSubBlock = (fetchBrickCubeModelId(airSelf) != 0u);
    for (int i = 0; i < 4; ++i) {
        ivec3 nbB = bSelf + offs[i];
        ivec3 nbAir = nbB + nStep;
        if (i > 0) {
            if (isBrickOpaqueAt(nbAir)) continue;
            if (i == 3) {
                if (isBrickOpaqueAt(airSelf + tAxisA * dA) && isBrickOpaqueAt(airSelf + tAxisB * dB)) continue;
            }
        }
        uint slot = findPatchSlot(packPatchKey(nbB, faceDir, 0u));
        if (slot != 0xFFFFFFFFu) {
            // 子体素视线守卫：当邻格或本格前方存在半砖/楼梯/薄门等子体素遮挡物时，精确检验两点间空气连线是否被阻断！
            if (selfHasSubBlock || fetchBrickCubeModelId(nbAir) != 0u ||
                (i == 3 && (fetchBrickCubeModelId(airSelf + tAxisA * dA) != 0u || fetchBrickCubeModelId(airSelf + tAxisB * dB) != 0u))) {
                uint pf6 = (patches[slot].albedoAndFlags >> 26u) & 63u;
                vec3 pNbAir = patchCenterWorldWithFrac(nbB, faceDir, 0u, pf6) + geomN * 0.03;
                vec3 seg = pNbAir - pSelfAir;
                float segLen = length(seg);
                if (segLen > 0.04 && traceBricksOpaqueDist(pSelfAir, seg / segLen, 0.01, segLen - 0.01) >= 0.0) {
                    continue;
                }
            }
            acc += evalPatchLobes(slot, geomN, shadingN) * wts[i];
            wSum += wts[i];
        }
    }
    return (wSum > 1e-4) ? (acc / wSum) : vec3(0.0);
}

// ---- 7. 无栈前序 Skip-Pointer 层次光源树（LightBVH）确定性求积（0 随机噪点、0 栈溢出） ----
vec3 evaluateSingleEmissiveLight(EmissiveLight L, vec3 P, vec3 N, vec3 V,
                                 vec3 alb, float rough, float metal,
                                 bool diffuseOnly, float powerScale, bool coloredGlass) {
    vec3 toL = L.posAndArea.xyz - P;
    float dist2 = dot(toL, toL);
    if (dist2 > 2304.0 || dist2 < 1e-5) return vec3(0.0);
    float dist = sqrt(dist2);
    vec3 lDir = toL / dist;
    float nDotL = dot(N, lDir);
    if (nDotL <= 0.0) return vec3(0.0);
    bool isOmni = (dot(L.normalAndMat.xyz, L.normalAndMat.xyz) < 0.01);
    float lCos = isOmni ? 1.0 : dot(L.normalAndMat.xyz, -lDir);
    if (lCos <= 0.0 || L.posAndArea.w <= 1e-5) return vec3(0.0);

    float maxLD = max(dist - 0.08, 0.01);
    // 局部自发光光源阴影走纯 64-bit L2 砖块单趟透射（完整保留墙体/树叶/染色玻璃投影，彻底消灭 1,701 微 BLAS any-hit 停顿！）
    vec3 vis = traceOpticalTransmittanceBricksOnly(P + N * 0.015, lDir, maxLD, coloredGlass);
    if (dot(vis, vec3(1.0)) <= 1e-4) return vec3(0.0);

    vec3 lightRad = L.radianceAndPower.xyz * powerScale;
    GpuMaterial lMat = fetchMaterial(floatBitsToUint(L.normalAndMat.w));
    if ((lMat.modeFlagsTex.y & 48u) != 0u) {
        float lSeed = dot(floor(L.posAndArea.xyz), vec3(1.7, 0.7, 2.9));
        lightRad *= (0.85 + 0.11 * sin(ubo.sunRadiance.w * 11.3 + lSeed)
                          + 0.06 * cos(ubo.sunRadiance.w * 21.7 + lSeed * 1.9));
    }
    float geomTerm = (L.posAndArea.w * lCos * nDotL) / (0.55 + dist2 * 0.65);
    if (diffuseOnly) {
        return lightRad * vis * geomTerm;
    }
    vec3 f = (rough > 0.48 && metal < 0.25)
        ? (alb * INV_PI * (1.0 - metal))
        : evalBrdf(N, V, lDir, alb, rough, metal);
    return min(f * lightRad * vis * geomTerm, vec3(8.0));
}

// 计算围绕相机的 4m 对齐三维局部光源网格原点
ivec3 computeLightGridOrigin() {
    ivec3 c4 = ivec3(floor(ubo.camPosAndTanHalfFov.xyz)) >> 2;
    return (c4 - ivec3(16, 8, 16)) << 2;
}

// O(1) L2 常驻三维局部光源网格确定性求积（0 树遍历、0 栈、0 线程束空转、地下深处岩浆零成本剔除！）
vec3 evaluateLightBvhDeterministic(vec3 P, vec3 N, vec3 V, vec3 alb, float rough, float metal,
                                   bool diffuseOnly, uint maxShadowed, bool coloredGlass) {
    if (ubo.counts.z == 0u) return vec3(0.0);
    ivec3 org = computeLightGridOrigin();
    ivec3 gc = (ivec3(floor(P)) - org) >> 2;
    if (gc.x < 0 || gc.x >= LGRID_DIMS.x || gc.y < 0 || gc.y >= LGRID_DIMS.y || gc.z < 0 || gc.z >= LGRID_DIMS.z) {
        return vec3(0.0);
    }
    uint cIdx = uint((gc.y * LGRID_DIMS.z + gc.z) * LGRID_DIMS.x + gc.x);
    uint cellCnt = min(lightGridCells[cIdx].count, 15u);
    if (cellCnt == 0u) return vec3(0.0);

    uint topIdx[8];
    float topScore[8];
    uint topCount = 0u;
    uint cap = min(maxShadowed, 8u);

    float maxScoreSeen = 0.0;
    for (uint i = 0u; i < cellCnt; ++i) {
        uint li = lightGridCells[cIdx].idx[i];
        EmissiveLight L = orderedLights[li];
        vec3 toL = L.posAndArea.xyz - P;
        float ld2 = dot(toL, toL);
        if (ld2 > 361.0 || ld2 < 1e-5) continue;
        float nDotL = dot(N, toL * inversesqrt(ld2));
        if (nDotL <= 0.0) continue;
        float score = (L.radianceAndPower.w * nDotL) / (0.55 + ld2 * 0.65);
        if (score < 0.024 || (topCount >= 2u && score < maxScoreSeen * 0.06)) continue;
        maxScoreSeen = max(maxScoreSeen, score);
        if (topCount < cap) {
            topIdx[topCount] = li;
            topScore[topCount] = score;
            ++topCount;
        } else {
            uint minK = 0u;
            for (uint k = 1u; k < cap; ++k) if (topScore[k] < topScore[minK]) minK = k;
            if (score > topScore[minK]) {
                topIdx[minK] = li;
                topScore[minK] = score;
            }
        }
    }

    vec3 total = vec3(0.0);
    for (uint i = 0u; i < topCount; ++i) {
        total += evaluateSingleEmissiveLight(
            orderedLights[topIdx[i]], P, N, V, alb, rough, metal, diffuseOnly, 1.0, coloredGlass);
    }
    return total;
}

// ---- 8. 解析次级天空与主天空（复用 3D 体积云穹顶） ----
vec3 evaluateAnalyticSky(vec3 dir) {
    bool isEndDim = ((ubo.counts.w & 128u) != 0u);
    if (isEndDim) {
        float horiz = exp(-abs(dir.y) * 5.2);
        vec3 endSky = mix(vec3(0.020, 0.010, 0.048), ubo.skyHorizon.xyz * 0.95, horiz * 0.78);
        if (dir.y < 0.0) endSky *= mix(1.0, 0.22, clamp(-dir.y * 2.4, 0.0, 1.0));
        return endSky;
    }
    float rainAmt = float((ubo.counts.w >> 8u) & 0xFFu) * (1.0 / 255.0);
    bool isNight = ((ubo.counts.w & 16u) != 0u);
    bool hasOverworldSky = ((ubo.counts.w & 8u) == 0u);
    bool lightningFlash = ((ubo.counts.w & 64u) != 0u);

    float upT = clamp(dir.y, 0.0, 1.0);
    vec3 sky = mix(ubo.skyHorizon.xyz, ubo.skyZenith.xyz, pow(upT, 0.55));
    if (lightningFlash && hasOverworldSky) {
        sky += vec3(0.08, 0.07, 0.19) * (0.45 + 0.55 * upT);
    }
    if (dir.y < 0.0) sky *= mix(1.0, 0.32, clamp(-dir.y * 3.0, 0.0, 1.0));
    if (!hasOverworldSky) return sky;

    vec3 sunDir = normalize(ubo.sunDirAndRadius.xyz);
    float cosSun = dot(dir, sunDir);
    if (sunDir.y > -0.10) {
        if (!isNight) {
            float clearW = (1.0 - rainAmt * 0.72);
            float mie = pow(max(cosSun, 0.0), 8.0) * 0.16 * clearW + pow(max(cosSun, 0.0), 64.0) * 0.45 * clearW;
            vec3 sunTint = mix(vec3(1.0, 0.50, 0.16), vec3(1.0, 0.94, 0.82), clamp(sunDir.y * 2.5, 0.0, 1.0));
            sky += sunTint * mie;
        } else {
            sky += vec3(0.62, 0.76, 1.0) * (pow(max(cosSun, 0.0), 22.0) * 0.14 * (1.0 - rainAmt * 0.70));
        }
    }
    return sky;
}

vec3 evaluatePrimarySkyFromHalf(vec2 screenUv, vec3 dir) {
    ivec2 sz = imageSize(uSkyHalfImg);
    vec2 f = screenUv * vec2(sz) - 0.5;
    ivec2 p0 = ivec2(floor(f));
    vec2 fr = clamp(f - vec2(p0), vec2(0.0), vec2(1.0));
    ivec2 maxP = sz - ivec2(1);
    vec4 s00 = imageLoad(uSkyHalfImg, clamp(p0 + ivec2(0, 0), ivec2(0), maxP));
    vec4 s10 = imageLoad(uSkyHalfImg, clamp(p0 + ivec2(1, 0), ivec2(0), maxP));
    vec4 s01 = imageLoad(uSkyHalfImg, clamp(p0 + ivec2(0, 1), ivec2(0), maxP));
    vec4 s11 = imageLoad(uSkyHalfImg, clamp(p0 + ivec2(1, 1), ivec2(0), maxP));
    vec4 skyPack = mix(mix(s00, s10, fr.x), mix(s01, s11, fr.x), fr.y);
    vec3 sky = skyPack.rgb;
    float cloudVis = clamp(skyPack.a, 0.0, 1.0);

    bool isEndDim = ((ubo.counts.w & 128u) != 0u);
    bool hasOverworldSky = ((ubo.counts.w & 8u) == 0u);
    bool isNight = ((ubo.counts.w & 16u) != 0u);
    float rainAmt = float((ubo.counts.w >> 8u) & 0xFFu) * (1.0 / 255.0);
    float timeSec = ubo.sunRadiance.w;

    if (isEndDim) {
        vec3 sCell = floor(dir * 210.0);
        float sh = hash31i(ivec3(sCell));
        if (sh > 0.992) {
            float tw = 0.55 + 0.45 * sin(timeSec * 2.6 + sh * 90.0);
            vec3 stCol = mix(vec3(0.76, 0.64, 1.0), vec3(0.55, 0.92, 0.98), fract(sh * 53.0));
            sky += stCol * (1.55 * tw * smoothstep(-0.35, 0.15, dir.y));
        }
        return sky;
    }
    if (!hasOverworldSky || cloudVis <= 0.01) return sky;

    vec3 sunDir = normalize(ubo.sunDirAndRadius.xyz);
    float cosSun = dot(dir, sunDir);
    if (sunDir.y > -0.10) {
        if (!isNight) {
            float sunAng = acos(clamp(cosSun, -1.0, 1.0));
            float sunRad = max(ubo.sunDirAndRadius.w, 0.015);
            if (sunAng < sunRad * 1.15) {
                float rNorm = clamp(sunAng / sunRad, 0.0, 1.0);
                float limb = sqrt(max(1.0 - rNorm * rNorm * 0.68, 0.0)) * smoothstep(1.12, 0.92, sunAng / sunRad);
                sky += ubo.sunRadiance.xyz * (3.4 * limb * (1.0 - rainAmt * 0.85) * cloudVis);
            }
        } else {
            float moonAng = acos(clamp(cosSun, -1.0, 1.0));
            float moonRad = 0.032;
            if (moonAng < moonRad * 1.08) {
                vec3 mRight = normalize(cross(vec3(0.0, 1.0, 0.0), sunDir));
                vec3 mUp = cross(sunDir, mRight);
                vec2 mUv = vec2(dot(dir, mRight), dot(dir, mUp)) / moonRad;
                float r2 = dot(mUv, mUv);
                float edgeAA = smoothstep(1.06, 0.92, sqrt(r2));
                float maria = smoothstep(0.32, 0.72, valueNoise2D(mUv * 2.6 + vec2(1.4, -0.8)) * 0.65
                                                   + valueNoise2D(mUv * 5.8 + vec2(4.2, 2.1)) * 0.35);
                float limbM = 0.78 + 0.22 * sqrt(max(1.0 - r2, 0.0));
                vec3 moonCol = mix(vec3(0.76, 0.82, 0.92), vec3(1.18, 1.24, 1.38), maria) * limbM;
                sky += moonCol * (2.6 * edgeAA * (1.0 - rainAmt * 0.80) * cloudVis);
            }
        }
    }
    if (isNight && rainAmt < 0.6 && dir.y > 0.06) {
        vec3 cell = floor(dir * 240.0);
        float h = fract(sin(dot(cell, vec3(12.9898, 78.233, 37.719))) * 43758.5453);
        if (h > 0.9955) {
            float twinkle = 0.65 + 0.35 * sin(timeSec * 3.0 + h * 100.0);
            sky += vec3(0.82, 0.90, 1.0) * (1.4 * twinkle * (1.0 - rainAmt) * cloudVis);
        }
    }
    return sky;
}

// 真实二维浅水波动场法线与焦散读取
vec2 sampleWaveGradient(vec2 worldXZ, uint parity) {
    vec2 g = (worldXZ - ubo.waveOriginAndIor.xy) / WAVE_CELL_M;
    ivec2 ig = ivec2(floor(g));
    if (ig.x < 1 || ig.x >= int(WAVE_GRID_N) - 2 || ig.y < 1 || ig.y >= int(WAVE_GRID_N) - 2) {
        return vec2(0.0);
    }
    uint iL = uint(ig.y) * WAVE_GRID_N + uint(ig.x - 1);
    uint iR = uint(ig.y) * WAVE_GRID_N + uint(ig.x + 1);
    uint iD = uint(ig.y - 1) * WAVE_GRID_N + uint(ig.x);
    uint iU = uint(ig.y + 1) * WAVE_GRID_N + uint(ig.x);
    float hL = (parity == 0u) ? waveStateA[iL].x : waveStateB[iL].x;
    float hR = (parity == 0u) ? waveStateA[iR].x : waveStateB[iR].x;
    float hD = (parity == 0u) ? waveStateA[iD].x : waveStateB[iD].x;
    float hU = (parity == 0u) ? waveStateA[iU].x : waveStateB[iU].x;
    return vec2(hR - hL, hU - hD) * (0.5 / WAVE_CELL_M);
}

float samplePhysicalCausticGain(vec2 worldXZ) {
    vec2 g = (worldXZ - ubo.waveOriginAndIor.xy) / WAVE_CELL_M - 0.5;
    ivec2 p0 = ivec2(floor(g));
    if (p0.x < 0 || p0.x >= int(WAVE_GRID_N) - 1 || p0.y < 0 || p0.y >= int(WAVE_GRID_N) - 1) {
        return 1.0;
    }
    vec2 fr = clamp(g - vec2(p0), vec2(0.0), vec2(1.0));
    float c00 = float(causticAccum[uint(p0.y) * WAVE_GRID_N + uint(p0.x)]) * (1.0 / 65536.0);
    float c10 = float(causticAccum[uint(p0.y) * WAVE_GRID_N + uint(p0.x + 1)]) * (1.0 / 65536.0);
    float c01 = float(causticAccum[uint(p0.y + 1) * WAVE_GRID_N + uint(p0.x)]) * (1.0 / 65536.0);
    float c11 = float(causticAccum[uint(p0.y + 1) * WAVE_GRID_N + uint(p0.x + 1)]) * (1.0 / 65536.0);
    float val = mix(mix(c00, c10, fr.x), mix(c01, c11, fr.x), fr.y);
    return clamp(val, 0.20, 4.50);
}

// 辅助功能开关解码
struct FeatureFlags {
    bool godRays;
    bool weatherFx;
    bool dimAtmo;
    bool coloredGlass;
    bool contactAo;
    bool microRelief;
    bool waterCaustics;
    bool antiPollution;
    bool portalFireFx;
    bool highShadows;
    uint cloudQ;
};

FeatureFlags decodeFeatures() {
    uint f = floatBitsToUint(ubo.skyZenith.w);
    bool valid = ((f & 1u) != 0u);
    FeatureFlags o;
    o.godRays       = !valid || ((f & 4u) != 0u);
    o.weatherFx     = !valid || ((f & 8u) != 0u);
    o.dimAtmo       = !valid || ((f & 16u) != 0u);
    o.coloredGlass  = !valid || ((f & 32u) != 0u);
    o.contactAo     = !valid || ((f & 64u) != 0u);
    o.microRelief   = !valid || ((f & 128u) != 0u);
    o.waterCaustics = !valid || ((f & 256u) != 0u);
    o.antiPollution = !valid || ((f & 512u) != 0u);
    o.portalFireFx  = !valid || ((f & 1024u) != 0u);
    o.highShadows   =  valid && ((f & 2048u) != 0u);
    o.cloudQ        =  valid ? ((f >> 12u) & 3u) : 2u;
    return o;
}

#endif
