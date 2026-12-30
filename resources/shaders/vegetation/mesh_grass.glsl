#type MESH
#version 460 core
#extension GL_EXT_mesh_shader : require
#extension GL_GOOGLE_include_directive : require

#include "../common/camera_types.glsl"

layout(local_size_x = 1, local_size_y = 1, local_size_z = 1) in;
layout(triangles, max_vertices = 8, max_primitives = 4) out;

layout(std430, set = 0, binding = 0) readonly buffer GrassInstanceBuffer {
    vec4 grassInstances[];
};

layout(set = 1, binding = 0) uniform CameraUBO {
    GPUCameraData camera;
};

layout(set = 2, binding = 0) uniform WindUBO {
    vec4 windDirectionAndSpeed;
    vec4 windGustParams;
    vec4 windPhases;  // x = sway (rad), y = gust (turns), z = turbulence (cells)
};

layout(push_constant) uniform PushConstants {
    vec4 baseColor;
    vec4 tipColor;
    float fadeStartDistance;
    float fadeEndDistance;
    float sssDistortion;
    float sssPower;
    float sssScale;
    uint billboardTextureIndex;
};

struct GrassPayload {
    uint instanceIndices[32];
    float distanceToCamera[32];
};

taskPayloadSharedEXT GrassPayload payload;

layout(location = 0) out vec3 outWorldPos[];
layout(location = 1) out vec3 outNormal[];
layout(location = 2) out vec2 outUV[];
layout(location = 3) out float outAlpha[];
layout(location = 4) flat out uint outVegType[];
layout(location = 5) flat out uint outTexIndex[];
layout(location = 6) flat out float outTint[];

float windHash(vec2 p) {
    return fract(sin(dot(p, vec2(127.1, 311.7))) * 43758.5453123);
}

vec3 calcWind(vec3 worldPos, float vertH, float windPhase) {
    float windSpeed = windDirectionAndSpeed.w;
    vec3 windDir = windDirectionAndSpeed.xyz;
    float gustStr = windGustParams.x;

    // windPhase is a constant offset per blade, so a change of the wind does not move it.
    float phase = dot(worldPos.xz, windDir.xz) * 0.5 + windPhases.x + windPhase;
    float baseSway = sin(phase) * 0.5 + 0.5;
    float gust = sin((windPhases.y + windPhase * 0.5) * 6.28318 + windHash(worldPos.xz * 0.01) * 6.28318) * 0.5 + 0.5;
    float strength = (baseSway + gust * gustStr) * windSpeed;
    float hFactor = vertH * vertH;

    vec3 disp = windDir * strength * hFactor;
    vec3 perpDir = vec3(-windDir.z, 0.0, windDir.x);
    disp += perpDir * sin(phase * 1.3 + 0.7) * 0.3 * hFactor * windSpeed;
    return disp;
}

void emitVert(uint i, vec3 wp, vec3 n, vec2 uv, float a, uint vt, uint ti, float tint) {
    gl_MeshVerticesEXT[i].gl_Position = camera.projection * camera.view * vec4(wp, 1.0);
    outWorldPos[i] = wp;
    outNormal[i] = n;
    outUV[i] = uv;
    outAlpha[i] = a;
    outVegType[i] = vt;
    outTexIndex[i] = ti;
    outTint[i] = tint;
}

void main() {
    uint instanceIdx = payload.instanceIndices[gl_WorkGroupID.x];
    float dist = payload.distanceToCamera[gl_WorkGroupID.x];

    uint base = instanceIdx * 4u;
    vec4 posAndRot = grassInstances[base];
    vec4 scaleAndDensity = grassInstances[base + 1u];
    vec4 colorTint = grassInstances[base + 2u];
    vec4 normalAndPad = grassInstances[base + 3u];

    vec3 rootPos = posAndRot.xyz;
    float rot = posAndRot.w;
    float bH = scaleAndDensity.x;
    float bW = scaleAndDensity.y;
    float wp = scaleAndDensity.w;
    uint vt = uint(colorTint.w + 0.5); // round to nearest uint
    uint ti = floatBitsToUint(colorTint.x); // texture index packed as uint bits
    uint bbMode = floatBitsToUint(colorTint.y);
    float tint = colorTint.z;

    // Align-to-normal: tilt the blade's up axis toward the terrain normal.
    // CPU stores (0,1,0) when alignment is disabled.
    vec3 upDir = (length(normalAndPad.xyz) > 0.001) ? normalize(normalAndPad.xyz) : vec3(0.0, 1.0, 0.0);

    float alpha = 1.0;
    if (dist > fadeStartDistance) {
        alpha = clamp(1.0 - (dist - fadeStartDistance) / (fadeEndDistance - fadeStartDistance), 0.0, 1.0);
    }

    float cr = cos(rot);
    float sr = sin(rot);

    // Billboard - use height as both height and width for square-ish billboard
    float bbSize = bH * 0.5;

    vec3 top = upDir * bH;

    if (bbMode == 1u) {
        // Camera-facing quad
        vec3 toCamera = normalize(camera.cameraPosition.xyz - rootPos);
        vec3 right = normalize(cross(upDir, toCamera));
        float hw = bbSize;

        vec3 w0 = calcWind(rootPos, 0.0, wp);
        vec3 w1 = calcWind(rootPos, 1.0, wp);

        SetMeshOutputsEXT(4, 2);
        emitVert(0, rootPos - right*hw + w0,        toCamera, vec2(0,1), alpha, vt, ti, tint);
        emitVert(1, rootPos + right*hw + w0,        toCamera, vec2(1,1), alpha, vt, ti, tint);
        emitVert(2, rootPos - right*hw + top + w1,  toCamera, vec2(0,0), alpha, vt, ti, tint);
        emitVert(3, rootPos + right*hw + top + w1,  toCamera, vec2(1,0), alpha, vt, ti, tint);
        gl_PrimitiveTriangleIndicesEXT[0] = uvec3(0,1,2);
        gl_PrimitiveTriangleIndicesEXT[1] = uvec3(1,3,2);
    } else {
        // Cross-billboard (X shape)
        float hw = bbSize;
        vec3 nA = normalize(vec3(sr, 0.0, cr));
        vec3 nB = normalize(vec3(cr, 0.0, -sr));

        vec3 w0 = calcWind(rootPos, 0.0, wp);
        vec3 w1 = calcWind(rootPos, 1.0, wp);

        vec3 a0 = vec3(-hw*cr, 0.0, -hw*sr);
        vec3 a1 = vec3( hw*cr, 0.0,  hw*sr);
        vec3 a2 = a0 + top;
        vec3 a3 = a1 + top;

        float cr90 = -sr, sr90 = cr;
        vec3 b0 = vec3(-hw*cr90, 0.0, -hw*sr90);
        vec3 b1 = vec3( hw*cr90, 0.0,  hw*sr90);
        vec3 b2 = b0 + top;
        vec3 b3 = b1 + top;

        SetMeshOutputsEXT(8, 4);
        emitVert(0, rootPos+a0+w0, nA, vec2(0,1), alpha, vt, ti, tint);
        emitVert(1, rootPos+a1+w0, nA, vec2(1,1), alpha, vt, ti, tint);
        emitVert(2, rootPos+a2+w1, nA, vec2(0,0), alpha, vt, ti, tint);
        emitVert(3, rootPos+a3+w1, nA, vec2(1,0), alpha, vt, ti, tint);
        emitVert(4, rootPos+b0+w0, nB, vec2(0,1), alpha, vt, ti, tint);
        emitVert(5, rootPos+b1+w0, nB, vec2(1,1), alpha, vt, ti, tint);
        emitVert(6, rootPos+b2+w1, nB, vec2(0,0), alpha, vt, ti, tint);
        emitVert(7, rootPos+b3+w1, nB, vec2(1,0), alpha, vt, ti, tint);
        gl_PrimitiveTriangleIndicesEXT[0] = uvec3(0,1,2);
        gl_PrimitiveTriangleIndicesEXT[1] = uvec3(1,3,2);
        gl_PrimitiveTriangleIndicesEXT[2] = uvec3(4,5,6);
        gl_PrimitiveTriangleIndicesEXT[3] = uvec3(5,7,6);
    }
}
