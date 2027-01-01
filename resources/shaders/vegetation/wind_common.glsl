// Shared wind functions for vegetation shaders
// Only what GLSL and glm have in common: test_wind_foliage.cpp includes this file and runs it.

// Wind UBO should be bound by the including shader
// Expected layout:
// vec4 windDirectionAndSpeed;  // xyz=direction, w=speed
// vec4 windGustParams;         // x=gustStrength, y=gustFrequency, z=turbulenceScale
// vec4 windPhases;             // x=sway (rad), y=gust (turns), z=turbulence (cells)

const float WIND_NOISE_CELLS = 256.0f;  // render::windTurbulencePeriod
const float WIND_WAVE_STEP = 0.78539816f;  // 45 degrees

float windHash(vec2 p) {
    return fract(sin(dot(p, vec2(127.1f, 311.7f))) * 43758.5453123f);
}

// The lattice repeats after WIND_NOISE_CELLS, so the scroll offset can wrap without a jump.
float windNoise(vec2 p) {
    vec2 i = mod(floor(p), WIND_NOISE_CELLS);
    vec2 n = mod(i + 1.0f, WIND_NOISE_CELLS);
    vec2 f = fract(p);
    f = f * f * (3.0f - 2.0f * f);

    float a = windHash(i);
    float b = windHash(vec2(n.x, i.y));
    float c = windHash(vec2(i.x, n.y));
    float d = windHash(n);

    return mix(mix(a, b, f.x), mix(c, d, f.x), f.y);
}

// x = the sway along the wind, y = the sway across it, both in [-1, 1].
// The waves run with the wind, but only along eight fixed directions, and fade between the nearest two. A wave along
// the wind itself moves its phase by distance * turn rate / 2 while the weather turns the wind: 1000 units from the
// origin the plants would shake several times faster than they sway.
vec2 windSway(vec2 position, vec2 windDir, float phase) {
    if (dot(windDir, windDir) < 1e-8f) windDir = vec2(1.0f, 0.0f);  // straight up or down: atan(0, 0) is undefined
    float turn = atan(windDir.y, windDir.x) / WIND_WAVE_STEP;
    float first = floor(turn);
    float angle0 = first * WIND_WAVE_STEP;
    float angle1 = angle0 + WIND_WAVE_STEP;
    float wave0 = phase - 0.5f * dot(position, vec2(cos(angle0), sin(angle0)));
    float wave1 = phase - 0.5f * dot(position, vec2(cos(angle1), sin(angle1)));
    return mix(vec2(sin(wave0), sin(wave0 * 1.3f + 0.7f)),
               vec2(sin(wave1), sin(wave1 * 1.3f + 0.7f)), turn - first);
}

// vertexHeight: normalized height along blade/branch [0,1] - 0=root, 1=tip
// worldPos: world-space position of the vertex
// phases: windPhases.xyz, plus a constant offset per instance if wanted
vec3 calculateWindDisplacement(vec3 worldPos, float vertexHeight,
                                vec4 windDirSpeed, vec4 gustParams, vec3 phases) {
    float windSpeed = windDirSpeed.w;
    vec3 windDir = vec3(windDirSpeed.x, windDirSpeed.y, windDirSpeed.z);
    vec2 position = vec2(worldPos.x, worldPos.z);
    float gustStrength = gustParams.x;
    float turbScale = gustParams.z;

    // Base wind sway
    vec2 sway = windSway(position, vec2(windDir.x, windDir.z), phases.x);
    float baseSway = sway.x * 0.5f + 0.5f;

    // Gust variation
    float gustPhase = phases.y + windHash(position * 0.01f);
    float gust = sin(gustPhase * 6.28318f) * 0.5f + 0.5f;
    gust = gust * gustStrength;

    // Spatial turbulence
    float turb = windNoise(position * turbScale + phases.z);

    // Combine - stronger at tip (vertexHeight^2 for quadratic falloff from root)
    float strength = (baseSway + gust) * (1.0f + turb * 0.5f) * windSpeed;
    float heightFactor = vertexHeight * vertexHeight;

    vec3 displacement = windDir * strength * heightFactor;

    // Add slight perpendicular motion for natural look
    vec3 perpDir = vec3(-windDir.z, 0.0f, windDir.x);
    displacement += perpDir * sway.y * 0.3f * heightFactor * windSpeed;

    return displacement;
}
