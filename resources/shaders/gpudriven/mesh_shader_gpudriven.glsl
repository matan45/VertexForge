#type MESH
#version 460 core
#extension GL_EXT_mesh_shader : require
#extension GL_GOOGLE_include_directive : require

#include "../common/gpu_types.glsl"
#include "../common/camera_types.glsl"
#include "../vegetation/wind_common.glsl"   // VK-1580 foliage wind: calculateWindDisplacement/windHash

const uint MESHLET_MAX_VERTICES = 64;
const uint MESHLET_MAX_PRIMITIVES = 124;

layout(local_size_x = 32, local_size_y = 1, local_size_z = 1) in;
layout(triangles, max_vertices = 64, max_primitives = 124) out;

layout(location = 0) out vec3 fragWorldPos[];
layout(location = 1) out vec3 fragNormal[];
layout(location = 2) out vec2 fragTexCoord[];
layout(location = 3) flat out uint fragDrawIndex[];
layout(location = 4) flat out uint fragMeshletIndex[];
layout(location = 5) flat out uint fragLodLevel[];
layout(location = 6) flat out vec4 fragInstanceAlbedo[];
layout(location = 7) flat out vec4 fragInstancePBR[];
layout(location = 8) flat out vec4 fragInstanceIBL[];

layout(set = 0, binding = 0) uniform CameraUBO {
    CameraData camera;
};

layout(std430, set = 1, binding = 0) readonly buffer PerDrawDataBuffer {
    PerDrawData perDrawData[];
};

// VK-1580 foliage wind. Object SSBO (binding 2, shared with the task stage) supplies the
// object-space AABB used to normalize vertex height; the wind UBO (binding 7) is the
// global grass WindSystem buffer. FLAG_FOLIAGE_WIND (bit 8) must match ObjectFlags::FoliageWind.
layout(std430, set = 1, binding = 2) readonly buffer ObjectBuffer {
    GPUObjectData objects[];
};

layout(std430, set = 1, binding = 7) readonly buffer WindBuffer {
    vec4 windDirectionAndSpeed;   // xyz = direction, w = speed
    vec4 windGustParams;          // x = gustStrength, y = gustFrequency, z = turbulenceScale
    vec4 windPhases;              // x = sway (rad), y = gust (turns), z = turbulence (cells)
};

const uint FLAG_FOLIAGE_WIND = 1u << 8;

layout(std430, set = 3, binding = 0) readonly buffer MeshletBuffer {
    GPUMeshlet meshlets[];
};

layout(std430, set = 3, binding = 1) readonly buffer MeshletVertexBuffer {
    uint meshletVertices[];
};

layout(std430, set = 3, binding = 2) readonly buffer MeshletPrimitiveBuffer {
    uint meshletPrimitives[];
};

layout(std430, set = 4, binding = 0) readonly buffer VertexBuffer {
    float vertexData[];
};

layout(std430, set = 5, binding = 0) readonly buffer BoneMatrices {
    mat4 boneMatrices[];
};

const uint MAX_MESHLETS_PER_PAYLOAD = 32;

struct MeshletPayload {
    uint drawIndex;
    uint meshletIndices[MAX_MESHLETS_PER_PAYLOAD];
    uint meshletCount;
    mat4 instanceModelMatrix;
    mat4 instanceNormalMatrix;
    uint instanceLodLevel;
    vec4 instanceAlbedo;
    vec4 instancePBR;
    vec4 instanceIBL;
};

taskPayloadSharedEXT MeshletPayload payload;

layout(push_constant) uniform PushConstants {
    uint baseDrawIndex;
    uint viewMode;
    float screenWidth;
    float screenHeight;
} pc;

shared vec3 sharedPositions[MESHLET_MAX_VERTICES];
shared vec3 sharedNormals[MESHLET_MAX_VERTICES];
shared vec2 sharedTexCoords[MESHLET_MAX_VERTICES];

uvec3 unpackPrimitive(uint packed) {
    return uvec3(
        packed & 0xFFu,
        (packed >> 8) & 0xFFu,
        (packed >> 16) & 0xFFu
    );
}

void main() {
    uint payloadMeshletIndex = gl_WorkGroupID.x;
    if (payloadMeshletIndex >= payload.meshletCount) {
        SetMeshOutputsEXT(0, 0);
        return;
    }

    uint globalMeshletIndex = payload.meshletIndices[payloadMeshletIndex];
    uint drawIndex = payload.drawIndex;
    GPUMeshlet meshlet = meshlets[globalMeshletIndex];
    PerDrawData drawData = perDrawData[drawIndex];

    uint vertexCount, primitiveCount;
    unpackMeshletCounts(meshlet.vertexPrimCount, vertexCount, primitiveCount);
    SetMeshOutputsEXT(vertexCount, primitiveCount);

    // Use instance-specific matrices from task shader payload
    mat4 modelMatrix = payload.instanceModelMatrix;
    mat3 normalMatrix = mat3(payload.instanceNormalMatrix);
    mat4 viewProjection = camera.projection * camera.view;

    // VK-1580 foliage wind: resolve the per-instance tip bend + height normalization once
    // (constant across the meshlet). Applied per-vertex below, scaled by height². Gated to
    // non-skinned foliage (bind-pose AABB is only valid for unskinned meshes). Evaluated at
    // the instance origin so the whole mesh bends coherently (no canopy shearing).
    bool  windActive  = (drawData.flags & FLAG_FOLIAGE_WIND) != 0u
                        && drawData.boneMatrixOffset == 0xFFFFFFFFu;
    vec3  windTipBend = vec3(0.0);
    float windMinY    = 0.0;
    float windInvH    = 0.0;
    if (windActive) {
        GPUObjectData windObj = objects[drawData.objectIndex];
        float windHeight = windObj.aabbMax.y - windObj.aabbMin.y;
        if (windHeight > 1e-4) {
            windMinY = windObj.aabbMin.y;
            windInvH = 1.0 / windHeight;
            vec3 windOrigin = payload.instanceModelMatrix[3].xyz;
            // Per-instance decorrelation: constant, so a change of the wind does not move it.
            float windSeed = windHash(windOrigin.xz) * 6.28318530718;
            vec3 phases = windPhases.xyz + windSeed * vec3(1.0, 0.5, 0.3);
            // vertexHeight = 1 => full tip displacement; per-vertex height² scaling below.
            windTipBend = calculateWindDisplacement(windOrigin, 1.0, windDirectionAndSpeed, windGustParams, phases);
        } else {
            windActive = false;
        }
    }

    uint numIterations = (vertexCount + gl_WorkGroupSize.x - 1) / gl_WorkGroupSize.x;
    for (uint iter = 0; iter < numIterations; iter++) {
        uint localVertexIndex = iter * gl_WorkGroupSize.x + gl_LocalInvocationID.x;
        if (localVertexIndex < vertexCount) {
            uint meshletLocalVertexIdx = meshletVertices[meshlet.vertexOffset + localVertexIndex];
            uint globalVertexIndex = meshlet.globalVertexOffset + meshletLocalVertexIdx;
            uint baseIdx = globalVertexIndex * 16;

            vec3 position = vec3(
                vertexData[baseIdx + 0],
                vertexData[baseIdx + 1],
                vertexData[baseIdx + 2]
            );
            vec3 normal = vec3(
                vertexData[baseIdx + 3],
                vertexData[baseIdx + 4],
                vertexData[baseIdx + 5]
            );

            if (drawData.boneMatrixOffset != 0xFFFFFFFFu) {
                ivec4 boneIndices = ivec4(
                    floatBitsToInt(vertexData[baseIdx + 8]),
                    floatBitsToInt(vertexData[baseIdx + 9]),
                    floatBitsToInt(vertexData[baseIdx + 10]),
                    floatBitsToInt(vertexData[baseIdx + 11])
                );
                vec4 boneWeights = vec4(
                    vertexData[baseIdx + 12],
                    vertexData[baseIdx + 13],
                    vertexData[baseIdx + 14],
                    vertexData[baseIdx + 15]
                );

                mat4 skinMatrix = mat4(0.0);
                float totalWeight = 0.0;
                for (int i = 0; i < 4; ++i) {
                    int boneIdx = boneIndices[i];
                    float weight = boneWeights[i];
                    if (boneIdx >= 0 && weight > 0.0) {
                        uint globalBoneIdx = drawData.boneMatrixOffset + uint(boneIdx);
                        skinMatrix += boneMatrices[globalBoneIdx] * weight;
                        totalWeight += weight;
                    }
                }

                if (totalWeight > 0.0) {
                    position = (skinMatrix * vec4(position, 1.0)).xyz;
                    normal = normalize(mat3(skinMatrix) * normal);
                }
            }

            sharedPositions[localVertexIndex] = position;
            sharedNormals[localVertexIndex] = normal;
            sharedTexCoords[localVertexIndex] = vec2(
                vertexData[baseIdx + 6],
                vertexData[baseIdx + 7]
            );
        }
    }

    barrier();

    for (uint iter = 0; iter < numIterations; iter++) {
        uint localVertexIndex = iter * gl_WorkGroupSize.x + gl_LocalInvocationID.x;
        if (localVertexIndex < vertexCount) {
            vec4 worldPos = modelMatrix * vec4(sharedPositions[localVertexIndex], 1.0);
            // VK-1580: add foliage-wind sway, anchored at the base (height²).
            if (windActive) {
                float vh = clamp((sharedPositions[localVertexIndex].y - windMinY) * windInvH, 0.0, 1.0);
                worldPos.xyz += windTipBend * (vh * vh);
            }
            fragWorldPos[localVertexIndex] = worldPos.xyz;
            fragNormal[localVertexIndex] = normalize(normalMatrix * sharedNormals[localVertexIndex]);
            fragTexCoord[localVertexIndex] = sharedTexCoords[localVertexIndex];
            fragDrawIndex[localVertexIndex] = drawIndex;
            fragMeshletIndex[localVertexIndex] = globalMeshletIndex;
            fragLodLevel[localVertexIndex] = payload.instanceLodLevel;
            fragInstanceAlbedo[localVertexIndex] = payload.instanceAlbedo;
            fragInstancePBR[localVertexIndex] = payload.instancePBR;
            fragInstanceIBL[localVertexIndex] = payload.instanceIBL;
            gl_MeshVerticesEXT[localVertexIndex].gl_Position = viewProjection * worldPos;
        }
    }

    uint numPrimIterations = (primitiveCount + gl_WorkGroupSize.x - 1) / gl_WorkGroupSize.x;
    for (uint iter = 0; iter < numPrimIterations; iter++) {
        uint localPrimIndex = iter * gl_WorkGroupSize.x + gl_LocalInvocationID.x;
        if (localPrimIndex < primitiveCount) {
            uint packedPrimitive = meshletPrimitives[meshlet.primitiveOffset + localPrimIndex];
            uvec3 indices = unpackPrimitive(packedPrimitive);
            gl_PrimitiveTriangleIndicesEXT[localPrimIndex] = indices;
        }
    }
}

#type FRAGMENT
#version 460 core
#extension GL_EXT_nonuniform_qualifier : require
#extension GL_GOOGLE_include_directive : require

#include "../common/gpu_types.glsl"
#include "../common/camera_types.glsl"
#include "../common/lighting_functions.glsl"
#include "../common/gi_sampling.glsl"
#include "../common/lod_crossfade.glsl"
#include "../common/wetness.glsl"
#include "../common/snow_accumulation.glsl"
// VK-1493: toon primitives + the set-1 binding-6 profile table. toon_lighting.glsl MUST
// follow lighting_functions.glsl (needs its light structs + attenuation helpers).
#include "../common/toon_shading.glsl"
#include "../common/toon_lighting.glsl"

layout(location = 0) in vec3 fragWorldPos;
layout(location = 1) in vec3 fragNormal;
layout(location = 2) in vec2 fragTexCoord;
layout(location = 3) in flat uint fragDrawIndex;
layout(location = 4) in flat uint fragMeshletIndex;
layout(location = 5) in flat uint fragLodLevel;
layout(location = 6) in flat vec4 fragInstanceAlbedo;
layout(location = 7) in flat vec4 fragInstancePBR;
layout(location = 8) in flat vec4 fragInstanceIBL;

layout(location = 0) out vec4 outColor;
#ifdef WBOIT_ENABLED
layout(location = 1) out float outRevealage;
#endif

layout(set = 0, binding = 0) uniform CameraUBO {
    CameraData camera;
};

layout(set = 0, binding = 1) uniform samplerCube irradianceMap;
layout(set = 0, binding = 2) uniform samplerCube prefilterMap;
layout(set = 0, binding = 3) uniform sampler2D brdfLUT;

// VK-1574: Y-axis rotation of an IBL sample direction (cs = vec2(cos(theta), sin(theta))).
vec3 iblRotateY(vec3 v, vec2 cs) {
    return vec3(cs.x * v.x + cs.y * v.z, v.y, -cs.y * v.x + cs.x * v.z);
}

layout(std430, set = 1, binding = 0) readonly buffer PerDrawDataBuffer {
    PerDrawData perDrawData[];
};

layout(set = 2, binding = 0) uniform sampler2D bindlessTextures[];

#ifdef SELECTION_COVERAGE_ENABLED
layout(std430, set = 15, binding = 0) readonly buffer SelectionBits {
    uint selectionBits[];
};
layout(r32ui, set = 15, binding = 1) uniform uimage2D selectionVisibility;
const uint SELECTION_COVERAGE_WRITE_BIT = 0x1000u;
#endif

#ifdef SVT_ENABLED
// VK-1209 material Streamed Virtual Textures. UE5-style: the physical BC7 atlas lives in the
// bindless heap (sampled as bindlessTextures[atlasIndex]); only the page table / feedback /
// per-image info ride the mesh pipeline's OWN set 1 (bindings 3/4/5) — no new descriptor set,
// so the crowded shared set space is untouched. Compiled only when SVT is active.
#include "../common/vt_types.glsl"
layout(std430, set = 1, binding = 3) readonly buffer SVTPageTable { uint svtPageTable[]; };
layout(std430, set = 1, binding = 4) buffer SVTFeedback { uint svtFeedback[]; };
layout(std430, set = 1, binding = 5) readonly buffer SVTImageInfoBuffer { VTImageInfo svtImageInfo[]; };
#define VT_PAGE_TABLE svtPageTable
#define VT_FEEDBACK svtFeedback
#include "../common/vt_sampling.glsl"
const uint SVT_TAG_BIT = 0x80000000u;
#endif

#ifdef RVT_TERRAIN_BLEND_ENABLED
// VK-1620 mesh-into-terrain blending. UE5's flagship RVT feature: a prop samples the terrain's
// runtime virtual texture at its own world XZ and fades its surface toward the terrain's within a
// height band above the ground, so rocks and cliffs melt into the terrain instead of meeting it at
// a hard contact line.
//
// This is the SECOND virtual texture instance in this shader — material SVT above is the first —
// which is why vt_sampling.glsl was split: its include guard and fixed function names allowed only
// one. The include below is a no-op when SVT already pulled it, and emits the stateless helpers
// when it did not; vt_lookup_impl.glsl is then instantiated under a distinct name against the
// terrain's page table.
//
// Only the page table and params ride a descriptor (set 1, bindings 8/9). The atlas planes come
// through the bindless heap — their slots travel in the image info's padding, exactly as SVT
// carries its BC7 atlas slot — so this adds no descriptor set to a pipeline already at the
// 16-bound-set ceiling. There is deliberately NO feedback binding: see updateRVTBlendResources.
#include "../common/vt_sampling.glsl"
layout(std430, set = 1, binding = 8) readonly buffer RVTBlendPageTable { uint rvtPageTable[]; };
layout(std430, set = 1, binding = 9) readonly buffer RVTBlendParams {
    VTImageInfo img;      // pad0/pad1/pad2 = bindless slots for the albedo / ORM / height planes
    vec2 worldMin;        // terrain XZ origin
    vec2 invWorldExtent;  // 1 / (worldMax - worldMin)
    float virtualResTexels;
    float heightMin;      // world-height plane decode range (the terrain's AUTHORED min/max)
    float heightRange;
    float pad;
} rvt;
#undef VT_PAGE_TABLE
#define VT_PAGE_TABLE rvtPageTable
#undef VT_FEEDBACK        // this instance never writes feedback
#define VT_LOOKUP_FN vtLookupRVT
#include "../common/vt_lookup_impl.glsl"

const uint FLAG_BLEND_TO_TERRAIN = 1u << 0; // ObjectFlags::BlendToTerrain (GPUDrivenTypes.hpp)

// How much terrain to mix in, `d` metres above the terrain surface. MUST stay equivalent to
// material::terrainBlendAlpha() in utilities/material/TerrainBlendCurve.hpp, which is what the CPU
// test pins. d <= 0 gives 1 and d >= band gives 0 straight out of the clamped smoothstep — neither
// is a special case, and adding a branch for them would be the thing that lets the two drift.
float terrainBlendAlpha(float d, float band, float contrast)
{
    return pow(1.0 - smoothstep(0.0, band, d), contrast);
}
#endif

layout(push_constant) uniform PushConstants {
    uint baseDrawIndex;
    uint viewMode;
    float screenWidth;
    float screenHeight;
    uint hiZMipLevels;
} pc;

// Light structs provided by lighting_functions.glsl include

layout(std430, set = 6, binding = 0) readonly buffer DirectionalLightBuffer {
    DirectionalLight directionalLights[];
};

layout(std430, set = 6, binding = 1) readonly buffer PointLightBuffer {
    PointLight pointLights[];
};

layout(std430, set = 6, binding = 2) readonly buffer SpotLightBuffer {
    SpotLight spotLights[];
};

layout(std140, set = 6, binding = 3) uniform LightCountsUBO {
    LightCounts lightCounts;
};

struct ClusterGridParams {
    uvec4 gridDimensions;
    vec4 screenParams;
    vec4 depthParams;
    mat4 invProjection;
    vec4 clusterScale;
    vec4 clusterBias;
};

layout(std140, set = 7, binding = 0) uniform ClusterParamsUBO {
    ClusterGridParams clusterParams;
};

struct ClusterLightData {
    uint offset;
    uint counts;
};

layout(std430, set = 8, binding = 0) readonly buffer ClusterLightGridBuffer {
    ClusterLightData clusterLightGrid[];
};

layout(std430, set = 8, binding = 1) readonly buffer ClusterLightIndexListBuffer {
    uint lightIndexList[];
};

// ShadowData struct (must be before SSBO declaration)
#include "../common/shadow_sampling_types.glsl"

layout(std430, set = 9, binding = 0) readonly buffer ShadowDataBuffer {
    ShadowData shadowData[];
};

layout(std430, set = 9, binding = 1) readonly buffer PageTableBuffer {
    uint pageTable[];
};

// Comparison samplers (shadow filtering)
layout(set = 10, binding = 0) uniform sampler2DShadow physicalPoolShadow;
layout(set = 10, binding = 1) uniform sampler2D physicalPoolDepth;

// PCSS sampling functions
#define SHADOW_BUFFER shadowData
#define PAGE_TABLE pageTable
#include "../common/shadow_sampling.glsl"

#ifdef CAUSTICS_ENABLED
layout(set = CAUSTIC_SET, binding = 0) uniform sampler2D causticMap;
layout(set = CAUSTIC_SET, binding = 1) uniform CausticParamsUBO {
    float waterHeight;
    float causticStrength;
    float depthFalloff;
    float patchSize;
    float shoreWetRange;
    // VK-1614 retired shoreWetDarkening / shoreWetRoughness. This shader never read any of the three
    // shoreline fields (only waterHeight/causticStrength/depthFalloff/patchSize), so the block is kept
    // in layout lock-step with mesh_terrain.glsl and render::water::CausticParams and nothing else.
    float pad0;
    float pad1;
    float pad2;
} causticParams;
#include "../common/caustic_sampling.glsl"
#endif

// VK-1577: local reflection probes at set 0, bindings 4/5. Compiled in only when the scene actually
// has at least one baked probe, so a probe-free scene produces byte-identical code to before.
#ifdef REFLECTION_PROBES_ENABLED
#include "../common/reflection_probes.glsl"
#endif

// All three optional RT shadow masks share one descriptor set (set 13) so sets 15/16 stay free,
// keeping the fragment layout within 14 bound sets. Each binding is declared only under its macro;
// the matching binding in the shared set is written when that RT type is online (PARTIALLY_BOUND).
#ifdef RT_SHADOW_ENABLED
layout(set = 13, binding = 0) uniform sampler2D rtShadowMask;                 // directional (VK-1150)
#endif

#ifdef RT_SPOT_SHADOW_ENABLED
// Per-spot-light RT shadow masks (VK-1175). One array slice per budgeted spot light; a light's
// GPUSpotLight.rtMaskSlice indexes the slice (-1 = stays on VSM).
layout(set = 13, binding = 1) uniform sampler2DArray rtSpotShadowMaskArray;
#endif

#ifdef RT_POINT_SHADOW_ENABLED
// Per-point-light RT shadow masks (VK-1176). One array slice per budgeted point light; a light's
// GPUPointLight.rtMaskSlice indexes the slice (-1 = stays on VSM).
layout(set = 13, binding = 2) uniform sampler2DArray rtPointShadowMaskArray;
#endif

#ifdef WORLD_MASK_ENABLED
// Plugin world-space mask (VK-1359): XZ-projected over worldMinMax bounds.
// WORLD_MASK_SET is 11, or 14 when GI probes occupy set 11.
layout(set = WORLD_MASK_SET, binding = 0) uniform sampler2D worldMaskTexture;
layout(set = WORLD_MASK_SET, binding = 1) uniform WorldMaskUBO {
    vec4 worldMinMax;          // minX, minZ, maxX, maxZ
    float terrainDimMin;
    float entityDiscardBelow;
    uint flags;                // bit0 enabled, bit1 affectsTerrain, bit2 affectsEntities
    float _padWM;
} worldMask;
#endif

float sampleDirectionalShadowHybrid(int shadowIndex, int shadowMode,
                                     vec3 worldPos, vec3 N, float viewZ, vec3 cameraPos) {
#ifdef RT_SHADOW_ENABLED
    // Optional RT override (off by default): when active, the ray-traced mask wins full-screen.
    if (lightCounts.rtShadowActive != 0u) {
        vec2 screenUV = gl_FragCoord.xy / vec2(pc.screenWidth, pc.screenHeight);
        return texture(rtShadowMask, screenUV).r;
    }
#endif
    if (shadowIndex < 0) return 1.0;
    // shadowMode 1 = VSM clipmap (the unified default directional shadow on all GPUs).
    if (shadowMode == 1) return sampleDirectionalVSM(shadowIndex, worldPos, N);
    return 1.0;
}

float sampleSpotShadowHybrid(int shadowIndex, int rtMaskSlice, vec3 worldPos, vec3 N) {
#ifdef RT_SPOT_SHADOW_ENABLED
    // Optional RT override (off by default): when active and this light owns a mask slice,
    // the ray-traced mask wins; otherwise fall through to the always-available VSM base.
    if (lightCounts.rtSpotShadowActive != 0u && rtMaskSlice >= 0) {
        vec2 screenUV = gl_FragCoord.xy / vec2(pc.screenWidth, pc.screenHeight);
        return texture(rtSpotShadowMaskArray, vec3(screenUV, float(rtMaskSlice))).r;
    }
#endif
    return sampleSpotShadow(shadowIndex, worldPos, N);
}

float samplePointShadowHybrid(int baseShadowIndex, int rtMaskSlice, vec3 worldPos, vec3 N,
                              vec3 lightPos, float lightRadius) {
#ifdef RT_POINT_SHADOW_ENABLED
    // Optional RT override (off by default): when active and this light owns a mask slice,
    // the ray-traced mask wins; otherwise fall through to the always-available VSM base.
    if (lightCounts.rtPointShadowActive != 0u && rtMaskSlice >= 0) {
        vec2 screenUV = gl_FragCoord.xy / vec2(pc.screenWidth, pc.screenHeight);
        return texture(rtPointShadowMaskArray, vec3(screenUV, float(rtMaskSlice))).r;
    }
#endif
    return samplePointShadow(baseShadowIndex, worldPos, N, lightPos, lightRadius);
}

const uint LIGHT_INDEX_MASK = 0x7FFFFFFFu;

float linearizeDepth(float windowZ) {
    float near = clusterParams.depthParams.x;
    float far = clusterParams.depthParams.y;
    float denominator = max(far - windowZ * (far - near), 0.0001);
    return near * far / denominator;
}

uint getClusterIndex(vec2 fragCoord, float viewZ) {
    float clampedZ = max(viewZ, clusterParams.depthParams.x);

    uint tileX = uint(fragCoord.x / clusterParams.screenParams.z);
    uint tileY = uint(fragCoord.y / clusterParams.screenParams.w);

    float logRatio = log(clampedZ / clusterParams.depthParams.x);
    uint slice = uint(logRatio * clusterParams.depthParams.w);

    tileX = min(tileX, clusterParams.gridDimensions.x - 1u);
    tileY = min(tileY, clusterParams.gridDimensions.y - 1u);
    slice = min(slice, clusterParams.gridDimensions.z - 1u);

    return tileX + tileY * clusterParams.gridDimensions.x +
           slice * clusterParams.gridDimensions.x * clusterParams.gridDimensions.y;
}

const uint INVALID_TEXTURE_INDEX = 0xFFFFFFFF;
const uint FLAG_ALPHA_MASK = 1u << 4;
const uint FLAG_TRANSLUCENT = 1u << 5;
const uint FLAG_ADDITIVE_BLEND = 1u << 10;

const uint MAX_BINDLESS_TEXTURES = 16384u; // core/BindlessConstants.hpp

// Neither INVALID_TEXTURE_INDEX nor an index with SVT_TAG_BIT is that small.
bool isValidTexture(uint index) {
    return index < MAX_BINDLESS_TEXTURES;
}

#ifdef SVT_ENABLED
// VK-1482: INVALID_TEXTURE_INDEX (0xFFFFFFFF) has bit 31 set and would alias SVT_TAG_BIT — an
// unbound material slot must never route into the SVT path (it OOB-read svtImageInfo[0x7FFFFFFF]
// and OOB-atomicOr'd the feedback buffer, corrupting ao/normal/emission on every unbound slot).
// C++ producers only ever emit a bindless slot (bit 31 clear), SVT_TAG_BIT | imageId, or
// INVALID_TEXTURE_INDEX, so excluding the sentinel exactly isolates real tags.
// Mirror: render::gpudriven::svtIsTaggedIndex (SVTManager.hpp).
bool isSVTTagged(uint index) {
    return index != INVALID_TEXTURE_INDEX && (index & SVT_TAG_BIT) != 0u;
}
#endif

// A material texture index is sampleable if it's a normal bindless index OR (SVT on) an
// SVT-tagged index. When SVT is off this is exactly isValidTexture (byte-identical).
bool isSampleableTexture(uint index) {
#ifdef SVT_ENABLED
    if (isSVTTagged(index)) return true;
#endif
    return isValidTexture(index);
}

// Sample a material texture. SVT-tagged indices resolve through the page table into the bindless
// atlas (with a whole-image fallback while a page streams in) and emit a feedback request; all
// other indices are a plain bindless sample. Off = plain bindless sample.
vec4 sampleMaterialTex(uint index, vec2 uv, vec2 dx, vec2 dy) {
#ifdef SVT_ENABLED
    if (isSVTTagged(index)) {
        VTImageInfo img = svtImageInfo[index & 0x7FFFFFFFu];
        uint atlasIndex = img.pad0;
        uint fallbackIndex = img.pad1;
        // VK-1480: wrap the UV into [0,1) for the page lookup + feedback so tiled (UV>1) materials
        // request/sample the correct pages. Keep the ORIGINAL uv/derivatives for the desired-mip
        // estimate and the whole-image fallback — fract() at a wrap seam produces derivative spikes
        // that would otherwise pick the wrong mip.
        vec2 wuv = fract(uv);
        uint mip = uint(max(vtDesiredMip(uv, float(img.pagesX0 * VT_PAGE_INTERIOR)), 0.0));
        if (vtFeedbackFragment(gl_FragCoord.xy))
            vtWriteFeedback(img, wuv, mip);
        VTSample s = vtLookup(img, wuv, mip);
        if (s.valid)
            return textureLod(bindlessTextures[nonuniformEXT(atlasIndex)], s.uv, 0.0);
        return textureGrad(bindlessTextures[nonuniformEXT(fallbackIndex)], uv, dx, dy);
    }
#endif
    return textureGrad(bindlessTextures[nonuniformEXT(index)], uv, dx, dy);
}

vec3 unpackORM(vec4 ormSample) {
    return vec3(ormSample.r, ormSample.g, ormSample.b);
}

void main() {
#ifdef WORLD_MASK_ENABLED
    // Plugin world mask: discard fragments where the XZ-projected mask is below the
    // threshold (e.g. fog-of-war hidden entities). Outside the bounds = unaffected.
    if ((worldMask.flags & 5u) == 5u) {   // enabled & affectsEntities
        vec2 maskUV = (fragWorldPos.xz - worldMask.worldMinMax.xy)
                    / (worldMask.worldMinMax.zw - worldMask.worldMinMax.xy);
        if (all(greaterThanEqual(maskUV, vec2(0.0))) && all(lessThanEqual(maskUV, vec2(1.0)))) {
            if (texture(worldMaskTexture, maskUV).r < worldMask.entityDiscardBelow) {
                discard;
            }
        }
    }
#endif

    PerDrawData drawData = perDrawData[fragDrawIndex];

    vec3 N = normalize(fragNormal);
    vec3 V = normalize(camera.cameraPos - fragWorldPos);

    uint albedoIdx = drawData.textureIndices0.x;
    uint normalIdx = drawData.textureIndices0.y;
    uint ormIdx = drawData.textureIndices0.z;
    uint metallicIdx = drawData.textureIndices0.w;
    uint roughnessIdx = drawData.textureIndices1.x;
    uint aoIdx = drawData.textureIndices1.y;
    uint emissionIdx = drawData.textureIndices1.z;

    vec2 texCoords = fragTexCoord;
    if (drawData.shaderGroupIndex == 1u) {
        texCoords += vec2(camera.time * 0.1, 0.0);
    }

    vec2 texDx = dFdx(fragTexCoord);
    vec2 texDy = dFdy(fragTexCoord);

    // Per-instance PBR override (when hasOverride flag is set)
    vec4 matAlbedo = drawData.albedo;
    vec4 matParams = drawData.materialParams;
    float matIblDiffuse = drawData.iblDiffuse;
    float matIblSpecular = drawData.iblSpecular;

    if (fragInstanceIBL.w > 0.5) {
        matAlbedo = fragInstanceAlbedo;
        matParams = fragInstancePBR;
        matIblDiffuse = fragInstanceIBL.x;
        matIblSpecular = fragInstanceIBL.y;
    }

    vec3 albedo = matAlbedo.rgb;
    float alpha = matAlbedo.a;

    if (isSampleableTexture(albedoIdx)) {
        vec4 albedoSample = sampleMaterialTex(albedoIdx, texCoords, texDx, texDy);
        albedo = albedoSample.rgb;
        // VK-1573: per-instance albedo tint over the sampled texture. Gated on the hasOverride flag
        // (fragInstanceIBL.w) so non-override instances (all normal meshes) are byte-identical; only
        // foliage-tinted / runtime-override instances multiply the texture by their per-instance albedo.
        if (fragInstanceIBL.w > 0.5) albedo *= fragInstanceAlbedo.rgb;
        alpha = albedoSample.a;
#ifdef SVT_ENABLED
        // VK-1480: an SVT albedo tile can carry alpha ~= 0 (BC7 alpha in uncovered/streaming texels),
        // which the color*alpha output premultiply would collapse to black. Opaque materials do not
        // use albedo alpha, so force full opacity for them; alpha-mask/translucent/additive keep it.
        if (isSVTTagged(albedoIdx) &&
            (drawData.flags & (FLAG_ALPHA_MASK | FLAG_TRANSLUCENT | FLAG_ADDITIVE_BLEND)) == 0u) {
            alpha = 1.0;
        }
#endif
    }

    if ((drawData.flags & FLAG_ALPHA_MASK) != 0u) {
        float alphaCutoff = float((drawData.blendModeAndOpacity >> 8u) & 0xFFu) / 255.0;
        if (alpha < alphaCutoff) {
            discard;
        }
    }

    // LOD crossfade dithering — skip for translucent objects (dither + alpha blend = holes)
    {
        float crossfadeAlpha = extractCrossfadeAlpha(fragLodLevel);
        if (crossfadeAlpha > 0.0 && (drawData.flags & FLAG_TRANSLUCENT) == 0u) {
            if (ditherTest(gl_FragCoord.xy, crossfadeAlpha)) {
                discard;
            }
        }
    }

    if ((drawData.flags & FLAG_TRANSLUCENT) != 0u) {
        float materialOpacity = float(drawData.blendModeAndOpacity >> 16u) / 65535.0;
        alpha *= materialOpacity;
    }

#ifdef SELECTION_COVERAGE_ENABLED
    // Record the nearest fragment from the exact scene invocation that survived
    // alpha masking and LOD dithering. Normal-Z float bits are monotonically
    // ordered for [0,1], so atomicMin resolves arbitrary draw order. Bit zero is
    // 0 for selected and 1 for unselected/background; selected wins exact ties.
    if ((pc.viewMode & SELECTION_COVERAGE_WRITE_BIT) != 0u) {
        uint objectIndex = drawData.objectIndex;
        bool selected = (selectionBits[objectIndex >> 5u] &
                         (1u << (objectIndex & 31u))) != 0u;
        uint packedDepth = floatBitsToUint(gl_FragCoord.z) & 0xFFFFFFFEu;
        uint packedVisibility = packedDepth | (selected ? 0u : 1u);
        ivec2 pixel = ivec2(gl_FragCoord.xy);
        if (all(greaterThanEqual(pixel, ivec2(0))) &&
            all(lessThan(pixel, imageSize(selectionVisibility)))) {
            imageAtomicMin(selectionVisibility, pixel, packedVisibility);
        }
    }
#endif

    float metallic = matParams.x;
    float roughness = matParams.y;
    float ao = matParams.z;
    float emission = matParams.w;

    if (isSampleableTexture(ormIdx)) {
        vec3 ormValues = unpackORM(sampleMaterialTex(ormIdx, texCoords, texDx, texDy));
        ao = ormValues.x;
        roughness = ormValues.y;
        metallic = ormValues.z;
    } else {
        if (isSampleableTexture(metallicIdx)) {
            metallic = sampleMaterialTex(metallicIdx, texCoords, texDx, texDy).r;
        }
        if (isSampleableTexture(roughnessIdx)) {
            roughness = sampleMaterialTex(roughnessIdx, texCoords, texDx, texDy).r;
        }
        if (isSampleableTexture(aoIdx)) {
            ao = sampleMaterialTex(aoIdx, texCoords, texDx, texDy).r;
        }
    }

    if (isSampleableTexture(normalIdx)) {
        vec3 pos_dx = dFdx(fragWorldPos);
        vec3 pos_dy = dFdy(fragWorldPos);
        vec2 uv_dx = dFdx(fragTexCoord);
        vec2 uv_dy = dFdy(fragTexCoord);

        vec3 T = normalize(pos_dx * uv_dy.y - pos_dy * uv_dx.y);
        vec3 B = normalize(pos_dy * uv_dx.x - pos_dx * uv_dy.x);
        T = normalize(T - N * dot(N, T));
        B = cross(N, T);
        mat3 TBN = mat3(T, B, N);

        vec3 tangentNormal = sampleMaterialTex(normalIdx, texCoords, texDx, texDy).rgb * 2.0 - 1.0;
        N = normalize(TBN * tangentNormal);
    }

#ifdef RVT_TERRAIN_BLEND_ENABLED
    // VK-1620 mesh-into-terrain blending. Placed HERE — after the normal map has resolved N and the
    // ORM sample is final, before the weather stack — so a blended base picks up the same wetness
    // and snow the terrain beside it does, rather than being painted over them.
    if ((drawData.flags & FLAG_BLEND_TO_TERRAIN) != 0u)
    {
        // Explicit in-bounds test on the UNCLAMPED uv. mesh_terrain.glsl can clamp because a
        // terrain fragment is by definition inside the RVT footprint; a prop is not, and clamping
        // alone would make one sitting off the terrain blend to whatever the edge column holds.
        vec2 uvRaw = (fragWorldPos.xz - rvt.worldMin) * rvt.invWorldExtent;
        if (all(greaterThanEqual(uvRaw, vec2(0.0))) && all(lessThan(uvRaw, vec2(1.0))))
        {
            uint desiredMip = uint(max(vtDesiredMip(uvRaw, rvt.virtualResTexels), 0.0));
            VTSample s = vtLookupRVT(rvt.img, uvRaw, desiredMip);

            // A page-table hit is not enough: vtLookupRVT stops at the first VALID entry, and a
            // page that is mapped but not yet baked reads alpha 0. The terrain survives that by
            // falling back to its live 8-layer composite; a prop has no such fallback, so retry at
            // the pinned coarsest mip, which is always baked. That retry IS the graceful
            // degradation - the base reads blurry-but-plausible instead of not blending at all.
            vec4 orm = s.valid ? texture(bindlessTextures[nonuniformEXT(rvt.img.pad1)], s.uv) : vec4(0.0);
            if (orm.a < 0.5 && rvt.img.mipCount > 0u)
            {
                s = vtLookupRVT(rvt.img, uvRaw, rvt.img.mipCount - 1u);
                orm = s.valid ? texture(bindlessTextures[nonuniformEXT(rvt.img.pad1)], s.uv) : vec4(0.0);
            }

            if (s.valid && orm.a >= 0.5)
            {
                // Coverage renormalization, on EVERY plane including height. orm.a is the filtered
                // per-texel "baked with real content" bit, so a bilinear tap straddling covered and
                // cleared texels returns each channel pre-scaled by it. Skipping it on the height
                // plane would read the terrain as falsely LOW at every bake-quad seam and page
                // border, ringing the prop with un-blended geometry.
                float cov = orm.a;
                float hN = texture(bindlessTextures[nonuniformEXT(rvt.img.pad2)], s.uv).r / cov;
                float terrainY = rvt.heightMin + hN * rvt.heightRange;

                // instanceData.z holds {band, contrast} as two halfs — see
                // material::packTerrainBlendParams. Already clamped into range on the CPU, so this
                // does not re-clamp.
                vec2 bandContrast = unpackHalf2x16(drawData.instanceData.z);
                float a = terrainBlendAlpha(fragWorldPos.y - terrainY, bandContrast.x, bandContrast.y);

                if (a > 0.0)
                {
                    vec3 rvtAlbedo = texture(bindlessTextures[nonuniformEXT(rvt.img.pad0)], s.uv).rgb / cov;

                    // Terrain surface normal from the height plane's GRADIENT rather than from the
                    // RVT's tangent-normal plane: that plane exists only under the detail layout,
                    // and a terrain tangent frame (built against top-down XZ UVs) is meaningless on
                    // an arbitrary prop surface. Two forward differences at the resident page's
                    // texel size — the same world step mesh_terrain.glsl derives for its footprint.
                    float texelWorld = 1.0 / max(rvt.invWorldExtent.x * rvt.virtualResTexels, 1e-20);
                    float stepWorld = texelWorld * exp2(float(s.residentMip)); // not `step`: GLSL builtin
                    vec2 duv = vec2(stepWorld, stepWorld) * rvt.invWorldExtent;

                    VTSample sx = vtLookupRVT(rvt.img, uvRaw + vec2(duv.x, 0.0), s.residentMip);
                    VTSample sz = vtLookupRVT(rvt.img, uvRaw + vec2(0.0, duv.y), s.residentMip);

                    // Each tap renormalises by ITS OWN coverage, not the centre's: they are
                    // different texels and a tap one step away can straddle a bake-quad seam or a
                    // page border the centre does not. Reading them raw while the centre is divided
                    // by cov mixes two normalisations into one difference, tilting the gradient by
                    // tens of degrees and ringing every blended prop with a lighting seam aligned
                    // to the page grid — the exact artifact the note above says cov exists to stop.
                    //
                    // Below the same 0.5 threshold the outer guard uses, the tap carries no real
                    // content, so fall back to the centre height and let that side read flat.
                    float covX = sx.valid ? texture(bindlessTextures[nonuniformEXT(rvt.img.pad1)], sx.uv).a : 0.0;
                    float covZ = sz.valid ? texture(bindlessTextures[nonuniformEXT(rvt.img.pad1)], sz.uv).a : 0.0;
                    float hx = covX >= 0.5
                        ? (texture(bindlessTextures[nonuniformEXT(rvt.img.pad2)], sx.uv).r / covX) * rvt.heightRange + rvt.heightMin
                        : terrainY;
                    float hz = covZ >= 0.5
                        ? (texture(bindlessTextures[nonuniformEXT(rvt.img.pad2)], sz.uv).r / covZ) * rvt.heightRange + rvt.heightMin
                        : terrainY;
                    vec3 terrainN = normalize(vec3(terrainY - hx, stepWorld, terrainY - hz));

                    albedo = mix(albedo, rvtAlbedo, a);
                    ao        = mix(ao,        orm.r / cov, a);
                    roughness = mix(roughness, orm.g / cov, a);
                    metallic  = mix(metallic,  orm.b / cov, a);
                    N = normalize(mix(N, terrainN, a));
                    // Deliberately NOT blended: opacity and emission. A translucent or glowing
                    // prop's are its own, and mixing them toward opaque unlit terrain would read
                    // as the prop losing its material rather than meeting the ground.
                }
            }
        }
    }
#endif

    // Weather surface effects (wetness first, then snow on top)
    applyWetness(camera.wetness, albedo, roughness, metallic, N);
    applySnowAccumulation(camera.snowAccumulation, fragNormal, albedo, roughness, metallic, N);

    vec3 R = reflect(-V, N);
    vec3 F0 = mix(vec3(0.04), albedo, metallic);
    float NdotV = max(dot(N, V), 0.0);
    vec3 irradiance = texture(irradianceMap, iblRotateY(N, camera.iblRotation.xy)).rgb;
    vec3 prefilteredColor = textureLod(prefilterMap, iblRotateY(R, camera.iblRotation.xy), roughness * MAX_REFLECTION_LOD).rgb;
#ifdef REFLECTION_PROBES_ENABLED
    // VK-1577: local probes override the GLOBAL specular inside their bounds. Whatever weight the
    // probes do not claim falls through to the sky term computed just above, so the hand-off at a
    // probe boundary is a cross-fade rather than a switch. Diffuse `irradiance` is untouched by
    // design — probes are specular-only; diffuse stays on the global IBL + DDGI.
    float probeRemaining;
    vec3 probeSpecular = sampleReflectionProbes(R, fragWorldPos, roughness, probeRemaining);
    prefilteredColor = probeSpecular + prefilteredColor * probeRemaining;
#endif
    vec2 brdf = texture(brdfLUT, vec2(NdotV, roughness)).rg;

    vec3 specularScale;
    vec3 kD;
    multiScatterCompensation(F0, brdf, metallic, specularScale, kD);

    vec3 diffuse = irradiance * albedo * matIblDiffuse;
    vec3 specular = prefilteredColor * specularScale * matIblSpecular;

    float so = specularOcclusion(NdotV, ao, roughness);
    vec3 ambient = kD * diffuse * ao + specular * so;

    // VK-1493: toon setup. When the per-draw shading model is Toon, each light loop below
    // takes a banded branch; the PBR path stays byte-identical when isToon is false.
    // toonProfile is fetched only under isToon, so non-toon draws never index the SSBO.
    bool isToon = getShadingModel(drawData.flags) == SHADING_MODEL_TOON;
    ToonProfileGPU toonProfile;
    if (isToon) toonProfile = toonProfiles[getToonProfileIndex(drawData.flags)];
    vec3 toonSpecAccum = vec3(0.0);

    vec3 directLighting = vec3(0.0);
    float minShadow = 1.0;

    float linearZ = linearizeDepth(gl_FragCoord.z);

    if (lightCounts.pointCount > 0u || lightCounts.spotCount > 0u) {
        uint clusterIdx = getClusterIndex(gl_FragCoord.xy, linearZ);

        ClusterLightData clusterData = clusterLightGrid[clusterIdx];
        uint clusterPointCount = clusterData.counts & 0xFFFFu;
        uint clusterSpotCount = clusterData.counts >> 16u;
        uint lightOffset = clusterData.offset;

        for (uint i = 0u; i < clusterPointCount; ++i) {
            uint lightIdx = lightIndexList[lightOffset + i];
            PointLight light = pointLights[lightIdx];
            float shadow = samplePointShadowHybrid(light.shadowIndex, light.rtMaskSlice, fragWorldPos, N, light.position, light.radius);
            minShadow = min(minShadow, shadow);
            if (isToon) {
                vec3 spec;
                vec3 d = toonPointLight(toonProfile, fragWorldPos, N, V, albedo, light, shadow, spec);
                directLighting = toonCombineDiffuse(directLighting, d);
                toonSpecAccum = max(toonSpecAccum, spec);
            } else {
                directLighting += evaluatePointLight(fragWorldPos, N, V, albedo, metallic, roughness, F0, light) * shadow;
            }
        }

        for (uint i = 0u; i < clusterSpotCount; ++i) {
            uint packedIdx = lightIndexList[lightOffset + clusterPointCount + i];
            uint lightIdx = packedIdx & LIGHT_INDEX_MASK;
            SpotLight light = spotLights[lightIdx];
            float shadow = sampleSpotShadowHybrid(light.shadowIndex, light.rtMaskSlice, fragWorldPos, N);
            minShadow = min(minShadow, shadow);
            if (isToon) {
                vec3 spec;
                vec3 d = toonSpotLight(toonProfile, fragWorldPos, N, V, albedo, light, shadow, spec);
                directLighting = toonCombineDiffuse(directLighting, d);
                toonSpecAccum = max(toonSpecAccum, spec);
            } else {
                directLighting += evaluateSpotLight(fragWorldPos, N, V, albedo, metallic, roughness, F0, light) * shadow;
            }
        }
    }

    for (uint i = 0u; i < lightCounts.directionalCount; ++i) {
        DirectionalLight light = directionalLights[i];
        float shadow = (camera.disableShadows > 0.5)
            ? 1.0
            : sampleDirectionalShadowHybrid(light.shadowIndex, light.shadowMode, fragWorldPos, N, linearZ, camera.cameraPos);
        minShadow = min(minShadow, shadow);
        if (isToon) {
            vec3 spec;
            vec3 d = toonDirectionalLight(toonProfile, N, V, albedo, light, shadow, spec);
            directLighting = toonCombineDiffuse(directLighting, d);
            toonSpecAccum = max(toonSpecAccum, spec);
        } else {
            vec3 lightContrib = evaluateDirectionalLight(N, V, albedo, metallic, roughness, F0, light) * shadow;
#ifdef CAUSTICS_ENABLED
            float caustic = sampleCaustics(causticMap, causticParams.waterHeight, causticParams.causticStrength,
                                           causticParams.depthFalloff, causticParams.patchSize,
                                           fragWorldPos, light.direction);
            lightContrib *= (1.0 + caustic);
#endif
            directLighting += lightContrib;
        }
    }

    float shadowContrast = 1.0 + lightCounts.shadowIntensity * 2.0;
    float adjustedShadow = pow(minShadow, shadowContrast);
    float ambientShadowFactor = mix(1.0, adjustedShadow, lightCounts.shadowIntensity);
    ambient *= ambientShadowFactor;

    float emissionMultiplier = emission;
    if (drawData.shaderGroupIndex == 2u) {
        emissionMultiplier *= cos(camera.time);
    }

    vec3 emissive = vec3(0.0);
    if (isSampleableTexture(emissionIdx)) {
        emissive = sampleMaterialTex(emissionIdx, texCoords, texDx, texDy).rgb * emissionMultiplier;
    } else {
        emissive = albedo * emissionMultiplier;
    }

    vec3 giContribution = vec3(0.0);
#ifdef GI_ENABLED
    float cameraDist = length(camera.cameraPos - fragWorldPos);
    vec3 giIrradiance = sampleProbeGI(fragWorldPos, N, cameraDist);
    giContribution = giIrradiance * albedo * kD;
    // Reduce ambient proportionally to GI strength to avoid double-counting
    // When GI is zero (probes not converged), ambient stays full
    float giStrength = min(length(giIrradiance), 1.0);
    ambient *= mix(1.0, 0.3, giStrength);
#endif

    // VK-1493: toon finalize. directLighting already holds the luminance-max banded diffuse
    // from the loops; add the crisp specular blob(s) + view rim, replace ambient with flat
    // GI (irradiance * albedo * giScale), and drop probe GI to avoid double-counting. The
    // PBR path is byte-identical when isToon is false (this block is skipped).
    if (isToon) {
        directLighting += toonSpecAccum;
        directLighting += toonRim(toonProfile, NdotV);
        ambient = irradiance * albedo * toonProfile.diffParams.w; // giScale
        giContribution = vec3(0.0);
    }

    // VK-1574: global IBL intensity + tint (applied once; covers both PBR and toon ambient).
    ambient *= camera.iblTintIntensity.a * camera.iblTintIntensity.rgb;

    vec3 color = ambient + directLighting + giContribution + emissive;

    uint viewModeValue = pc.viewMode & 0xFFu;

    if (viewModeValue == 1u) {
        uint h = fragMeshletIndex;
        h = ((h >> 16) ^ h) * 0x45d9f3b;
        h = ((h >> 16) ^ h) * 0x45d9f3b;
        h = (h >> 16) ^ h;

        vec3 meshletColor = vec3(
            float((h >> 0) & 0xFFu) / 255.0,
            float((h >> 8) & 0xFFu) / 255.0,
            float((h >> 16) & 0xFFu) / 255.0
        );
        meshletColor = normalize(meshletColor + 0.1) * 0.8;
        color = meshletColor;
    }

    if (viewModeValue == 2u) {
        vec3 lodColors[4] = vec3[4](
            vec3(0.0, 1.0, 0.0),
            vec3(1.0, 1.0, 0.0),
            vec3(1.0, 0.5, 0.0),
            vec3(1.0, 0.0, 0.0)
        );
        uint lod = min(fragLodLevel & 0xFFu, 3u);
        color = mix(color, lodColors[lod], 0.5);
    }

    if (viewModeValue == 3u) {
        float dx = max(length(texDx), length(texDy));
        float mipLevel = log2(max(dx * 1024.0, 1.0));
        mipLevel = clamp(mipLevel, 0.0, 10.0);

        vec3 mipColors[5] = vec3[5](
            vec3(0.0, 0.0, 1.0),
            vec3(0.0, 1.0, 1.0),
            vec3(0.0, 1.0, 0.0),
            vec3(1.0, 1.0, 0.0),
            vec3(1.0, 0.0, 0.0)
        );

        float t = mipLevel / 2.0;
        int idx = clamp(int(floor(t)), 0, 3);
        vec3 mipColor = mix(mipColors[idx], mipColors[idx + 1], fract(t));
        color = mipColor;
    }

    if (viewModeValue == 4u) {
        uint clusterIdx = getClusterIndex(gl_FragCoord.xy, linearZ);

        uint h = clusterIdx;
        h = ((h >> 16) ^ h) * 0x45d9f3b;
        h = ((h >> 16) ^ h) * 0x45d9f3b;
        h = (h >> 16) ^ h;

        vec3 clusterColor = vec3(
            float((h >> 0) & 0xFFu) / 255.0,
            float((h >> 8) & 0xFFu) / 255.0,
            float((h >> 16) & 0xFFu) / 255.0
        );
        clusterColor = normalize(clusterColor + 0.1) * 0.8;
        color = clusterColor;
    }

    if (viewModeValue == 5u) {
        float near = clusterParams.depthParams.x;
        float far = clusterParams.depthParams.y;
        float normalizedDepth = clamp((linearZ - near) / (far - near), 0.0, 1.0);

        vec3 depthColors[5] = vec3[5](
            vec3(0.0, 0.0, 1.0),
            vec3(0.0, 1.0, 1.0),
            vec3(0.0, 1.0, 0.0),
            vec3(1.0, 1.0, 0.0),
            vec3(1.0, 0.0, 0.0)
        );
        float t = normalizedDepth * 4.0;
        int idx = clamp(int(floor(t)), 0, 3);
        color = mix(depthColors[idx], depthColors[idx + 1], fract(t));
    }

    if (viewModeValue == 6u) {
        float totalShadow = 1.0;

        for (uint i = 0u; i < lightCounts.directionalCount; ++i) {
            DirectionalLight light = directionalLights[i];
            float shadow = sampleDirectionalShadowHybrid(light.shadowIndex, light.shadowMode, fragWorldPos, N, linearZ, camera.cameraPos);
            totalShadow = min(totalShadow, shadow);
        }

        if (lightCounts.pointCount > 0u || lightCounts.spotCount > 0u) {
            uint clusterIdx = getClusterIndex(gl_FragCoord.xy, linearZ);
            ClusterLightData clusterData = clusterLightGrid[clusterIdx];
            uint clusterPointCount = clusterData.counts & 0xFFFFu;
            uint clusterSpotCount = clusterData.counts >> 16u;
            uint lightOffset = clusterData.offset;

            for (uint i = 0u; i < clusterPointCount; ++i) {
                uint packedIdx = lightIndexList[lightOffset + i];
                uint lightIdx = packedIdx & LIGHT_INDEX_MASK;
                PointLight light = pointLights[lightIdx];
                if (light.shadowIndex >= 0) {
                    float shadow = samplePointShadow(light.shadowIndex, fragWorldPos, N, light.position, light.radius);
                    totalShadow = min(totalShadow, shadow);
                }
            }

            for (uint i = 0u; i < clusterSpotCount; ++i) {
                uint packedIdx = lightIndexList[lightOffset + clusterPointCount + i];
                uint lightIdx = packedIdx & LIGHT_INDEX_MASK;
                SpotLight light = spotLights[lightIdx];
                if (light.shadowIndex >= 0) {
                    float shadow = sampleSpotShadow(light.shadowIndex, fragWorldPos, N);
                    totalShadow = min(totalShadow, shadow);
                }
            }
        }

        vec3 shadowColor = mix(vec3(0.1, 0.1, 0.3), vec3(1.0, 0.95, 0.9), totalShadow);
        color = shadowColor;
    }

    // Clipmap/Cascade Level Visualization
    if (viewModeValue == 14u) {
        color = vec3(0.2);
        for (uint i = 0u; i < lightCounts.directionalCount; ++i) {
            DirectionalLight light = directionalLights[i];
            if (light.shadowIndex < 0) continue;

            int levelCount = int(SHADOW_BUFFER[light.shadowIndex].rangeParams.z);
            float baseExtent = SHADOW_BUFFER[light.shadowIndex].rangeParams.x;
            float worldDist = length(fragWorldPos - camera.cameraPos);

            if (light.shadowMode == 1) {
                // Clipmap: level by world distance
                float lvl = max(log2(max(worldDist, baseExtent) / baseExtent), 0.0);
                int levelIdx = clamp(int(lvl), 0, levelCount - 1);
                float t = float(levelIdx) / max(float(levelCount - 1), 1.0);
                // Blue(near) → Cyan → Green → Yellow → Red(far)
                color = mix(vec3(0.0, 0.2, 1.0), vec3(1.0, 0.2, 0.0), t);
                // Show level boundaries as bright lines
                float frac = fract(lvl);
                if (frac < 0.02 || frac > 0.98) color = vec3(1.0);
            } else {
                // CSM: cascade by view depth
                float linearZ = linearizeDepth(gl_FragCoord.z);
                vec3 cascadeColors[4] = vec3[](
                    vec3(1.0, 0.2, 0.2), vec3(1.0, 0.7, 0.2),
                    vec3(0.9, 0.9, 0.2), vec3(0.2, 1.0, 0.3));
                int cascadeIdx = 0;
                for (int c = 0; c < min(levelCount, 4); ++c) {
                    if (linearZ < SHADOW_BUFFER[light.shadowIndex + c].rangeParams.y) {
                        cascadeIdx = c; break;
                    }
                    cascadeIdx = c;
                }
                color = cascadeColors[cascadeIdx];
            }
        }
    }

    // Shadow UV Visualization
    if (viewModeValue == 15u) {
        color = vec3(0.0);
        for (uint i = 0u; i < lightCounts.directionalCount; ++i) {
            DirectionalLight light = directionalLights[i];
            if (light.shadowIndex < 0) continue;
            ShadowData sd = SHADOW_BUFFER[light.shadowIndex];
            vec4 lsPos = sd.viewProjection * vec4(fragWorldPos, 1.0);
            vec2 uv = lsPos.xy * 0.5 + 0.5;
            // Red = U, Green = V, Blue = valid page
            bool valid;
            vec2 physUV = vsmLookupPhysicalUV(sd, uv, valid);
            color = vec3(uv.x, uv.y, valid ? 0.5 : 0.0);
        }
    }

    // Overdraw Visualization - flat per-fragment color for heatmap accumulation
    if (viewModeValue == 20u) {
        // Output a flat low-intensity color per fragment.
        // With additive-like accumulation, overlapping fragments produce brighter colors.
        // Single coverage: green tint. Multiple: shifts toward yellow/red.
        float depth01 = gl_FragCoord.z;
        color = vec3(0.15, 0.4, 0.05); // Base green per fragment
    }

    // Ambient-input probe (viewMode 30, VK-1482) — works with SVT on OR off so the two can be compared.
    // R = matIblDiffuse (per-material IBL diffuse scale), G = irradiance brightness (IBL cubemap sample),
    // B = ao. The diffuse ambient term is proportional to R*G*B*albedo, so whichever channel drops when a
    // material darkens is the culprit input. alpha forced to 1 so it survives the output premultiply.
    if (viewModeValue == 30u) {
        float irr = max(max(irradiance.r, irradiance.g), irradiance.b);
        color = vec3(matIblDiffuse, irr, ao);
        alpha = 1.0;
    }

#ifdef WBOIT_ENABLED
    // Weighted Blended OIT (McGuire & Bavoil 2013)
    float viewZ = linearizeDepth(gl_FragCoord.z);
    float w = alpha * max(1e-2, min(3e3, 10.0 / (1e-5 + pow(viewZ / 200.0, 4.0))));
    outColor = vec4(color * alpha * w, alpha * w);
    outRevealage = alpha;
#else
    bool isAdditive = (drawData.flags & FLAG_ADDITIVE_BLEND) != 0u;
    if (isAdditive) {
        outColor = vec4(color * alpha, 0.0);
    } else {
        outColor = vec4(color * alpha, alpha);
    }
#endif
}
