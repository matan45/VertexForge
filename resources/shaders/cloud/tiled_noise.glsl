// Noise that repeats exactly: for textures that are read with a repeating sampler.
// The cells wrap in whole numbers, because GLSL may round mod() on floats either way.
// Only what GLSL and glm have in common: test_tiled_noise.cpp includes this file and runs it.

float hash3D(vec3 p)
{
    p = fract(p * vec3(0.1031f, 0.1030f, 0.0973f));
    p += dot(p, vec3(p.y, p.x, p.z) + 33.33f);
    return fract((p.x + p.y) * p.z);
}

vec3 hash3Dvec3(vec3 p)
{
    p = vec3(dot(p, vec3(127.1f, 311.7f, 74.7f)),
             dot(p, vec3(269.5f, 183.3f, 246.1f)),
             dot(p, vec3(113.5f, 271.9f, 124.6f)));
    return fract(sin(p) * 43758.5453123f);
}

// Brings a cell into [first, first + period). It may lie up to one period before `first`.
ivec3 wrapCell(ivec3 cell, ivec3 first, ivec3 period)
{
    return first + (cell - first + period) % period;
}

// Distance to the closest feature point. Repeats when p grows by `period`.
float tiledWorleyNoise3D(vec3 p, ivec3 period)
{
    ivec3 cell = ivec3(floor(p));
    vec3 inCell = fract(p);
    float closest = 1.0f;

    for (int x = -1; x <= 1; ++x)
    for (int y = -1; y <= 1; ++y)
    for (int z = -1; z <= 1; ++z)
    {
        ivec3 neighbour = ivec3(x, y, z);
        vec3 feature = hash3Dvec3(vec3(wrapCell(cell + neighbour, ivec3(0), period)));
        vec3 toFeature = vec3(neighbour) + feature - inCell;
        closest = min(closest, dot(toFeature, toFeature));
    }
    return sqrt(closest);
}

float latticeValue(ivec3 cell, ivec3 first, ivec3 period)
{
    return hash3D(vec3(wrapCell(cell, first, period)));
}

// Smooth value noise in [0, 1). p lies in [first, first + period), and the noise repeats after `period`.
float tiledPerlinNoise3D(vec3 p, ivec3 first, ivec3 period)
{
    ivec3 cell = ivec3(floor(p));
    vec3 f = fract(p);
    vec3 u = f * f * (3.0f - 2.0f * f);

    float x0 = mix(latticeValue(cell, first, period),
                   latticeValue(cell + ivec3(1, 0, 0), first, period), u.x);
    float x1 = mix(latticeValue(cell + ivec3(0, 1, 0), first, period),
                   latticeValue(cell + ivec3(1, 1, 0), first, period), u.x);
    float x2 = mix(latticeValue(cell + ivec3(0, 0, 1), first, period),
                   latticeValue(cell + ivec3(1, 0, 1), first, period), u.x);
    float x3 = mix(latticeValue(cell + ivec3(0, 1, 1), first, period),
                   latticeValue(cell + ivec3(1, 1, 1), first, period), u.x);

    return mix(mix(x0, x1, u.y), mix(x2, x3, u.y), u.z);
}

// One octave of a texture: uvw in [0, 1), `frequency` cells across it.
float tiledWorley(vec3 uvw, int frequency)
{
    return 1.0f - tiledWorleyNoise3D(uvw * float(frequency), ivec3(frequency));
}

float tiledPerlinWorley(vec3 uvw, int frequency)
{
    float perlin = tiledPerlinNoise3D(uvw * float(frequency), ivec3(0), ivec3(frequency));
    return mix(perlin, tiledWorley(uvw, frequency), 0.5f);
}
