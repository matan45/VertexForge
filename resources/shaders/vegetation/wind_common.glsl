// Shared wind functions for vegetation shaders

// Wind UBO should be bound by the including shader
// Expected layout:
// vec4 windDirectionAndSpeed;  // xyz=direction, w=speed
// vec4 windGustParams;         // x=gustStrength, y=gustFrequency, z=turbulenceScale
// vec4 windPhases;             // x=sway (rad), y=gust (turns), z=turbulence (cells)

const float WIND_NOISE_CELLS = 256.0;  // render::windTurbulencePeriod

float windHash(vec2 p) {
    return fract(sin(dot(p, vec2(127.1, 311.7))) * 43758.5453123);
}

// The lattice repeats after WIND_NOISE_CELLS, so the scroll offset can wrap without a jump.
float windNoise(vec2 p) {
    vec2 i = mod(floor(p), WIND_NOISE_CELLS);
    vec2 n = mod(i + 1.0, WIND_NOISE_CELLS);
    vec2 f = fract(p);
    f = f * f * (3.0 - 2.0 * f);

    float a = windHash(i);
    float b = windHash(vec2(n.x, i.y));
    float c = windHash(vec2(i.x, n.y));
    float d = windHash(n);

    return mix(mix(a, b, f.x), mix(c, d, f.x), f.y);
}

// vertexHeight: normalized height along blade/branch [0,1] - 0=root, 1=tip
// worldPos: world-space position of the vertex
// phases: windPhases.xyz, plus a constant offset per instance if wanted
vec3 calculateWindDisplacement(vec3 worldPos, float vertexHeight,
                                vec4 windDirSpeed, vec4 gustParams, vec3 phases) {
    float windSpeed = windDirSpeed.w;
    vec3 windDir = windDirSpeed.xyz;
    float gustStrength = gustParams.x;
    float turbScale = gustParams.z;

    // Base wind sway
    float phase = dot(worldPos.xz, windDir.xz) * 0.5 + phases.x;
    float baseSway = sin(phase) * 0.5 + 0.5;

    // Gust variation
    float gustPhase = phases.y + windHash(worldPos.xz * 0.01);
    float gust = sin(gustPhase * 6.28318) * 0.5 + 0.5;
    gust = gust * gustStrength;

    // Spatial turbulence
    float turb = windNoise(worldPos.xz * turbScale + phases.z);

    // Combine - stronger at tip (vertexHeight^2 for quadratic falloff from root)
    float strength = (baseSway + gust) * (1.0 + turb * 0.5) * windSpeed;
    float heightFactor = vertexHeight * vertexHeight;

    vec3 displacement = windDir * strength * heightFactor;

    // Add slight perpendicular motion for natural look
    vec3 perpDir = vec3(-windDir.z, 0.0, windDir.x);
    float perpSway = sin(phase * 1.3 + 0.7) * 0.3;
    displacement += perpDir * perpSway * heightFactor * windSpeed;

    return displacement;
}
