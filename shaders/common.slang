// Shared by every frame shader (#include "common.slang" first so the bindings below come first).
//
// Common bindings (the renderer binds these for every pass):
//   buffer 0   frame constants
//   texture 0  transmittance LUT       texture 3  sky panorama (lat-long, mips = rougher reflections)
//   texture 1  multi-scattering LUT    texture 4  sky irradiance (lat-long)
//   texture 2  sky-view LUT            texture 5  exposure (1x1, the value this frame's HDR is multiplied by)
//   sampler 0  linear clamp            sampler 1  linear, wraps horizontally (lat-long maps)
//
// Units: lighting is photometric (lux, cd/m^2). The world is in meters; the atmosphere works in kilometers.
// Compass: north = -Z, east = +X.

struct FrameConstants
{
    float4x4 viewProj;          // jittered when temporal upscaling is on
    float4x4 invViewProj;
    float4x4 viewProjNoJitter;
    float4x4 prevViewProj;      // last frame, unjittered
    float4x4 cascadeViewProj[4];
    float4 cascadeSplits;       // far view depth of each shadow cascade (m)
    float4 cascadeTexel;        // world size of one shadow texel per cascade (m)
    float4 cameraPos;           // xyz (m), w time (s)
    float4 cameraForward;       // xyz
    float4 viewport;            // width, height, 1/width, 1/height
    float4 lightDir[2];         // toward the sun [0] and moon [1]; w = angular radius (rad)
    float4 lightIlluminance[2]; // rgb illuminance above the atmosphere (lux)
    float4 mainLight;           // x index of the shadow-casting light, y shadow distance (m), z shadows on (1)
    float4 atmoRadii;           // x planet radius km, y atmosphere top km, z ground albedo, w Mie g
    float4 rayleigh;            // rgb scattering (1/km), w scale height (km)
    float4 mieScattering;       // rgb (1/km), w scale height (km)
    float4 mieExtinction;       // rgb (1/km)
    float4 ozone;               // rgb absorption (1/km), w layer center (km)
    float4 atmoParams;          // x ozone half width km, y camera altitude km, z night sky luminance, w ambient intensity
    float4 fog;                 // x extinction at y = 0 (1/m), y height falloff (1/m), z emissive cd/m^2 per unit, w aerial perspective scale
    float4 exposureParams;      // x compensation (stops), y fixed EV100, z auto (1), w dt (s)
    float4 post;                // x bloom strength, y instant adaptation (1), z frame index, w bloom levels
    float4 shadowParams;        // x atlas size px, y tile size px, z normal offset (texels), w unused
    float4 debug;               // x debug view (0 lit, 1 albedo, 2 normals, 3 material, 4 lighting, 5 shadows, 6 lod,
                                //   7 wireframe, 8 gi, 9 reflections), y 1 = raw output (skip exposure and tonemapping)
    float4 reflect;             // x 1 = traced reflections are added after the scene pass, y/z roughness where they
                                //   start/finish fading back to the sky panorama
    float4 weather;             // x cloud cover, y rain, z wetness, w lightning flash (0-1)
    float4 clouds;              // x base (world y, m), y thickness (m), zw wind drift (m, x/z)
    float4 cloudShadow;         // xy world xz of the cloud shadow map's corner, z its size (m), w 1 = clouds on
    float4 volFog;              // x volumetric fog range (m, 0 = off: all fog is analytic), y noise, zw wind (m/s)
    float4 waterInfo;           // x bodies, y the body the camera is under (-1 = none), z camera depth below it (m), w wave time
    float4 waterRect[4];        // xy center x/z, zw half extent (m)
    float4 waterParams[4];      // x rest level (world y), y clarity (m), z crest height (m), w 1 = ocean
    float4 waterColor[4];       // rgb body colour (linear), w wind (m/s)
    float4 waterTiles[4];       // xyz cascade tile sizes (m)
};

ConstantBuffer<FrameConstants> frame;  // buffer 0
Texture2D transmittanceLut;            // texture 0
Texture2D multiScatterLut;             // texture 1
Texture2D skyViewLut;                  // texture 2
Texture2D skyPanorama;                 // texture 3
Texture2D skyIrradiance;               // texture 4
Texture2D<float> exposureTex;          // texture 5
SamplerState linearClamp;              // sampler 0
SamplerState latLongSampler;           // sampler 1

static const float PI = 3.14159265;
static const float MAX_HDR = 60000.0; // stay under fp16 max after pre-exposure

float preExposure() { return exposureTex.Load(int3(0, 0, 0)); }

float luminance(float3 c) { return dot(c, float3(0.2126, 0.7152, 0.0722)); }

// Fullscreen triangle. uv (0,0) is the top-left of the target.
struct FullscreenOut
{
    float4 pos : SV_Position;
    float2 uv : TEXCOORD0;
};

FullscreenOut fullscreen(uint vid, float depth)
{
    FullscreenOut o;
    float2 p = float2((vid << 1) & 2, vid & 2);
    o.pos = float4(p * float2(2, -2) + float2(-1, 1), depth, 1);
    o.uv = p;
    return o;
}

// ---------------------------------------------------------------------------------------------
// Lat-long maps: u = compass bearing / 360 (0 = north), v = 0 at the zenith, 1 at the nadir.

float2 latLongUv(float3 d)
{
    float u = atan2(d.x, -d.z) / (2.0 * PI);
    return float2(u < 0.0 ? u + 1.0 : u, acos(clamp(d.y, -1.0, 1.0)) / PI);
}

float3 latLongDir(float2 uv)
{
    float phi = uv.x * 2.0 * PI, theta = uv.y * PI;
    return float3(sin(theta) * sin(phi), cos(theta), -sin(theta) * cos(phi));
}

// ---------------------------------------------------------------------------------------------
// Atmosphere (after Hillaire 2020, "A Scalable and Production Ready Sky and Atmosphere Rendering Technique").
// Positions are in km relative to the planet center; the camera sits at (0, R + altitude, 0).

float bottomRadius() { return frame.atmoRadii.x; }
float topRadius() { return frame.atmoRadii.y; }

// Nearest t >= 0 where the ray hits the sphere of radius r at the origin; -1 if none.
float raySphere(float3 ro, float3 rd, float r)
{
    float b = dot(ro, rd);
    float c = dot(ro, ro) - r * r;
    float d = b * b - c;
    if (d < 0.0)
        return -1.0;
    d = sqrt(d);
    float t0 = -b - d, t1 = -b + d;
    if (t0 >= 0.0)
        return t0;
    return t1 >= 0.0 ? t1 : -1.0;
}

struct Medium
{
    float3 rayleighS;
    float3 mieS;
    float3 scattering;
    float3 extinction;
};

Medium sampleMedium(float altitudeKm)
{
    float h = max(altitudeKm, 0.0);
    float densR = exp(-h / frame.rayleigh.w);
    float densM = exp(-h / frame.mieScattering.w);
    float densO = max(0.0, 1.0 - abs(h - frame.ozone.w) / frame.atmoParams.x);
    Medium m;
    m.rayleighS = frame.rayleigh.rgb * densR;
    m.mieS = frame.mieScattering.rgb * densM;
    m.scattering = m.rayleighS + m.mieS;
    m.extinction = m.rayleighS + frame.mieExtinction.rgb * densM + frame.ozone.rgb * densO;
    return m;
}

float rayleighPhase(float cosTheta)
{
    return 3.0 / (16.0 * PI) * (1.0 + cosTheta * cosTheta);
}

// Cornette-Shanks Mie phase function.
float miePhase(float g, float cosTheta)
{
    float k = 3.0 / (8.0 * PI) * (1.0 - g * g) / (2.0 + g * g);
    return k * (1.0 + cosTheta * cosTheta) / pow(max(1.0 + g * g - 2.0 * g * cosTheta, 1e-4), 1.5);
}

float henyeyGreenstein(float g, float cosTheta)
{
    return (1.0 - g * g) / (4.0 * PI * pow(max(1.0 + g * g - 2.0 * g * cosTheta, 1e-4), 1.5));
}

// Transmittance LUT parameterization (Bruneton).
float2 transmittanceUv(float viewHeight, float cosZenith)
{
    float R = bottomRadius(), Rt = topRadius();
    float H = sqrt(Rt * Rt - R * R);
    float rho = sqrt(max(0.0, viewHeight * viewHeight - R * R));
    float disc = viewHeight * viewHeight * (cosZenith * cosZenith - 1.0) + Rt * Rt;
    float d = max(0.0, -viewHeight * cosZenith + sqrt(max(disc, 0.0)));
    float dMin = Rt - viewHeight, dMax = rho + H;
    return float2((d - dMin) / (dMax - dMin), rho / H);
}

void transmittanceParams(float2 uv, out float viewHeight, out float cosZenith)
{
    float R = bottomRadius(), Rt = topRadius();
    float H = sqrt(Rt * Rt - R * R);
    float rho = H * uv.y;
    viewHeight = sqrt(rho * rho + R * R);
    float dMin = Rt - viewHeight, dMax = rho + H;
    float d = dMin + uv.x * (dMax - dMin);
    cosZenith = d == 0.0 ? 1.0 : (H * H - rho * rho - d * d) / (2.0 * viewHeight * d);
    cosZenith = clamp(cosZenith, -1.0, 1.0);
}

// Transmittance from a point at `viewHeight` (km from the planet center) to space. 0 if the ground is in the way.
float3 transmittanceToSpace(float viewHeight, float cosZenith)
{
    float R = bottomRadius();
    // Below the geometric horizon the ray hits the planet.
    float horizon = -sqrt(max(0.0, 1.0 - (R * R) / (viewHeight * viewHeight)));
    float fade = smoothstep(horizon - 0.01, horizon + 0.002, cosZenith);
    return transmittanceLut.SampleLevel(linearClamp, transmittanceUv(viewHeight, cosZenith), 0).rgb * fade;
}

float3 multiScattering(float viewHeight, float cosSunZenith)
{
    float2 uv = float2(cosSunZenith * 0.5 + 0.5, (viewHeight - bottomRadius()) / (topRadius() - bottomRadius()));
    uv = clamp(uv, 0.5 / 32.0, 1.0 - 0.5 / 32.0);
    return multiScatterLut.SampleLevel(linearClamp, uv, 0).rgb;
}

// Sky-view LUT: u = compass bearing, v non-linear in zenith angle with extra detail at the horizon.
float2 skyViewUv(float3 dir, float viewHeight)
{
    float R = bottomRadius();
    float vHorizon = sqrt(max(viewHeight * viewHeight - R * R, 0.0));
    float beta = acos(clamp(vHorizon / viewHeight, -1.0, 1.0));
    float zenithHorizon = PI - beta;
    float zenithAngle = acos(clamp(dir.y, -1.0, 1.0));
    float v;
    if (zenithAngle < zenithHorizon)
        v = (1.0 - sqrt(max(1.0 - zenithAngle / zenithHorizon, 0.0))) * 0.5;
    else
        v = sqrt(saturate((zenithAngle - zenithHorizon) / beta)) * 0.5 + 0.5;
    return float2(latLongUv(dir).x, v);
}

float3 skyViewDir(float2 uv, float viewHeight)
{
    float R = bottomRadius();
    float vHorizon = sqrt(max(viewHeight * viewHeight - R * R, 0.0));
    float beta = acos(clamp(vHorizon / viewHeight, -1.0, 1.0));
    float zenithHorizon = PI - beta;
    float zenithAngle;
    if (uv.y < 0.5)
    {
        float c = 1.0 - 2.0 * uv.y;
        zenithAngle = zenithHorizon * (1.0 - c * c);
    }
    else
    {
        float c = uv.y * 2.0 - 1.0;
        zenithAngle = zenithHorizon + beta * c * c;
    }
    float phi = uv.x * 2.0 * PI;
    return float3(sin(zenithAngle) * sin(phi), cos(zenithAngle), -sin(zenithAngle) * cos(phi));
}

float cameraHeightKm() { return bottomRadius() + frame.atmoParams.y; }

// World y = 0 is sea level.
float heightKmAt(float3 worldPos)
{
    return bottomRadius() + max(worldPos.y * 0.001, 0.0002);
}

// Sky radiance (cd/m^2, not pre-exposed) seen from the camera, without sun/moon disks or stars.
float3 skyRadiance(float3 dir)
{
    float2 uv = skyViewUv(dir, cameraHeightKm());
    return skyViewLut.SampleLevel(latLongSampler, uv, 0).rgb;
}

// Illuminance (lux) of light `i` arriving at a point, after the atmosphere.
float3 lightAt(int i, float heightKm)
{
    float3 L = frame.lightDir[i].xyz;
    return frame.lightIlluminance[i].rgb * transmittanceToSpace(heightKm, L.y);
}

// ---------------------------------------------------------------------------------------------

// Motion vector in UV units, from this frame's position to last frame's (what the temporal upscaler expects).
float2 motionVector(float4 curClip, float4 prevClip)
{
    float2 cur = curClip.xy / curClip.w, prev = prevClip.xy / prevClip.w;
    return (prev - cur) * float2(0.5, -0.5);
}

int debugView() { return int(frame.debug.x); }

float3 srgbToLinear(float3 c)
{
    return select(c <= 0.04045, c / 12.92, pow((max(c, 0.0) + 0.055) / 1.055, 2.4));
}

float3 linearToSrgb(float3 c)
{
    return select(c <= 0.0031308, c * 12.92, 1.055 * pow(max(c, 0.0), 1.0 / 2.4) - 0.055);
}

float hash12(float2 p)
{
    float3 p3 = frac(float3(p.xyx) * 0.1031);
    p3 += dot(p3, p3.yzx + 33.33);
    return frac((p3.x + p3.y) * p3.z);
}

float3 hash33(float3 p)
{
    p = frac(p * float3(0.1031, 0.1030, 0.0973));
    p += dot(p, p.yxz + 33.33);
    return frac((p.xxy + p.yxx) * p.zyx);
}

// ---------------------------------------------------------------------------------------------
// Ground fog: exponential height fog lit by the main light and the sky. `dist` may be huge (sky).

// Height fog optical depth from the camera along dir over dist meters.
float fogOpticalDepth(float3 dir, float dist)
{
    float k = frame.fog.y;
    float dy = dir.y * dist;
    float shape = abs(k * dy) > 1e-4 ? (1.0 - exp(-k * dy)) / (k * dy) : 1.0;
    return frame.fog.x * dist * exp(-k * frame.cameraPos.y) * shape;
}

// Height fog transmittance from the camera along dir over dist meters. With volumetric fog on, the first
// frame.volFog.x meters belong to the volumetric pass (fog.slang), so only the rest counts here.
float fogTransmittance(float3 dir, float dist)
{
    if (frame.fog.x <= 0.0)
        return 1.0;
    float od = fogOpticalDepth(dir, dist);
    if (frame.volFog.x > 0.0)
        od -= fogOpticalDepth(dir, min(dist, frame.volFog.x));
    return exp(-max(od, 0.0));
}

float3 applyFog(float3 color, float3 dir, float dist)
{
    if (frame.fog.x <= 0.0)
        return color;
    float T = fogTransmittance(dir, dist);
    int li = int(frame.mainLight.x);
    float3 L = frame.lightDir[li].xyz;
    float3 skyLight = skyIrradiance.SampleLevel(latLongSampler, float2(0.0, 0.0), 0).rgb / (2.0 * PI);
    // Far fog has no shadow map: the sun is dimmed by the average cloud cover instead.
    float cloudSun = frame.cloudShadow.w > 0.5 ? 1.0 - 0.85 * frame.weather.x * frame.weather.x : 1.0;
    float3 inscatter = lightAt(li, cameraHeightKm()) * henyeyGreenstein(0.5, dot(dir, L)) * cloudSun +
                       skyLight * frame.atmoParams.w;
    return color * T + inscatter * (1.0 - T);
}

// Haze transmittance between the camera and a point dist meters away (the full aerial perspective LUT arrives with
// volumetrics).
float3 hazeTransmittance(float dist)
{
    Medium m = sampleMedium(frame.atmoParams.y);
    return exp(-m.extinction * (dist * 0.001 * frame.fog.w));
}

// Haze and fog over dist meters along dir (from the camera; reflections use it for the reflected path too).
float3 applyAerialPerspective(float3 color, float3 dir, float dist)
{
    float3 T = hazeTransmittance(dist);
    // The sky-view LUT shows the ground below the horizon, so take the haze color just above it.
    float3 hazeDir = normalize(float3(dir.x, max(dir.y, 0.03), dir.z));
    color = color * T + skyRadiance(hazeDir) * (1.0 - T);
    return applyFog(color, dir, dist);
}

// What fraction of a surface's light reaches the camera through haze and fog.
float3 aerialTransmittance(float3 worldPos)
{
    float3 toP = worldPos - frame.cameraPos.xyz;
    float dist = length(toP);
    return hazeTransmittance(dist) * fogTransmittance(toP / max(dist, 1e-4), dist);
}

// World position of a pixel from the (jittered, reverse-Z) depth buffer. uv: 0..1, top-left origin.
float3 worldFromDepth(float2 uv, float depth)
{
    float4 p = mul(frame.invViewProj, float4(uv.x * 2.0 - 1.0, 1.0 - uv.y * 2.0, depth, 1.0));
    return p.xyz / p.w;
}

float2 signNotZero(float2 v) { return float2(v.x >= 0.0 ? 1.0 : -1.0, v.y >= 0.0 ? 1.0 : -1.0); }

// Octahedral mapping with +Y as the pole: unit vector <-> [-1, 1]^2.
float2 octEncode(float3 n)
{
    n /= abs(n.x) + abs(n.y) + abs(n.z);
    float2 p = n.xz;
    if (n.y < 0.0)
        p = (1.0 - abs(p.yx)) * signNotZero(p);
    return p;
}

float3 octDecode(float2 e)
{
    float3 v = float3(e.x, 1.0 - abs(e.x) - abs(e.y), e.y);
    if (v.y < 0.0)
        v.xz = (1.0 - abs(v.zx)) * signNotZero(v.xz);
    return normalize(v);
}

// Sunlight that gets through the clouds at a world position (1 without clouds). The cloud shadow map stores, for
// points at the middle of the cloud layer, how much light the layer lets through along the sun direction.
float cloudShadowAt(Texture2D shadowTex, float3 p)
{
    if (frame.cloudShadow.w < 0.5)
        return 1.0;
    int li = int(frame.mainLight.x);
    float3 L = frame.lightDir[li].xyz;
    float mid = frame.clouds.x + frame.clouds.y * 0.5;
    float3 q = p + L * ((mid - p.y) / max(L.y, 0.03));
    float2 uv = (q.xz - frame.cloudShadow.xy) / frame.cloudShadow.z;
    if (any(uv < 0.0) || any(uv > 1.0))
        return 1.0;
    return shadowTex.SampleLevel(linearClamp, uv, 0).r;
}

