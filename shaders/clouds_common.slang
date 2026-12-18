// Volumetric clouds: the cloud layer's density and lighting, shared by the cloud pass (clouds.slang), the sky
// panorama (atmosphere.slang: reflections and sky light see the clouds) and volumetric fog (wisps).
// Include right after common.slang: textures 6-7 (3D noise) and sampler 2 (repeat) are declared here.
//
// The layer is a spherical shell (the planet curves, so clouds sink toward the horizon) from frame.clouds.x to
// x + y meters above sea level. Density = a coverage map (where clouds are, from frame.weather.x) x a height profile
// x Perlin-Worley noise, eroded by finer Worley noise at the edges (Schneider 2015). Lighting: the sun through the
// cloud (Beer's law with a "powder" term and a few multiple-scattering octaves, Wrenninge 2015) plus sky light.

Texture3D cloudShapeTex;    // texture 6: R Perlin-Worley, GBA Worley 4/8/16 (64^3, tiles)
Texture3D cloudDetailTex;   // texture 7: RGB Worley 4/8/16 (32^3, tiles)
SamplerState cloudSampler;  // sampler 2: linear, repeat

static const float EARTH_RADIUS_M = 6360000.0;
static const float CLOUD_SIGMA = 0.045; // extinction (1/m) at density 1

float remap(float v, float lo, float hi, float newLo, float newHi)
{
    return newLo + (v - lo) / max(hi - lo, 1e-5) * (newHi - newLo);
}

float3 planetCenter() { return float3(frame.cameraPos.x, -EARTH_RADIUS_M, frame.cameraPos.z); }

// Height above sea level, following the planet's curve.
float altitudeM(float3 p) { return length(p - planetCenter()) - EARTH_RADIUS_M; }

// Distances along the ray to a sphere around the planet center (-1 when missed).
float2 sphereHits(float3 o, float3 d, float radius)
{
    float3 oc = o - planetCenter();
    float b = dot(oc, d);
    float c = dot(oc, oc) - radius * radius;
    float disc = b * b - c;
    if (disc < 0.0)
        return float2(-1.0, -1.0);
    float s = sqrt(disc);
    return float2(-b - s, -b + s);
}

// Where a ray from o is inside the cloud layer: [start, end] (end <= start: never).
float2 cloudSegment(float3 o, float3 d, float maxDist)
{
    float rIn = EARTH_RADIUS_M + frame.clouds.x, rOut = rIn + frame.clouds.y;
    float h = altitudeM(o);
    float2 inner = sphereHits(o, d, rIn), outer = sphereHits(o, d, rOut);
    float t0, t1;
    if (h < frame.clouds.x) // below: from the base up to the top
    {
        t0 = inner.y;
        t1 = outer.y;
    }
    else if (h < frame.clouds.x + frame.clouds.y) // inside
    {
        t0 = 0.0;
        t1 = inner.x > 0.0 ? inner.x : outer.y;
    }
    else // above
    {
        t0 = outer.x;
        t1 = inner.x > 0.0 ? inner.x : outer.y;
    }
    return float2(max(t0, 0.0), min(t1, maxDist));
}

// Local cloud cover 0-1: the global cover (frame.weather.x) varied by large-scale noise, so there are clear and
// cloudy regions. Overcast (cover near 1) fills everything.
float cloudCoverage(float2 xz)
{
    float cover = frame.weather.x;
    float2 uv = (xz + frame.clouds.zw * 0.6) / 30000.0;
    float n = cloudShapeTex.SampleLevel(cloudSampler, float3(uv, 0.37), 0).g * 0.65 +
              cloudShapeTex.SampleLevel(cloudSampler, float3(uv * 2.7, 0.71), 0).b * 0.35;
    float c = saturate(cover + (n - 0.5) * 0.7 * (1.0 - cover));
    return max(c, saturate((cover - 0.85) * 6.67));
}

// Density 0-1 at p. `detail`: erode edges with the fine noise (skipped for shadow and light rays).
float cloudDensity(float3 p, bool detail)
{
    float h = (altitudeM(p) - frame.clouds.x) / frame.clouds.y;
    if (h <= 0.0 || h >= 1.0)
        return 0.0;
    float c = cloudCoverage(p.xz);
    if (c <= 0.02)
        return 0.0;
    // Rounded bottoms; tops lower where the cover is thin (fair-weather cumulus) and the full layer when thick.
    float top = lerp(0.35, 0.95, c);
    float profile = smoothstep(0.0, 0.08, h) * (1.0 - smoothstep(top * 0.55, top, h));
    float3 q = float3(p.x + frame.clouds.z, p.y, p.z + frame.clouds.w) / 4800.0;
    float4 s = cloudShapeTex.SampleLevel(cloudSampler, q, 0);
    float wfbm = s.g * 0.625 + s.b * 0.25 + s.a * 0.125;
    float shape = saturate(remap(s.r, (wfbm - 1.0) * 0.5, 1.0, 0.0, 1.0)); // billowy
    float d = saturate(remap(shape * profile, 1.0 - c, 1.0, 0.0, 1.0));
    if (detail && d > 0.0)
    {
        float3 dq = float3(p.x + frame.clouds.z * 1.6, p.y, p.z + frame.clouds.w * 1.6) / 900.0;
        float3 dn = cloudDetailTex.SampleLevel(cloudSampler, dq, 0).rgb;
        float dfbm = dn.r * 0.625 + dn.g * 0.25 + dn.b * 0.125;
        float erode = lerp(dfbm, 1.0 - dfbm, saturate(h * 3.0)) * 0.4; // wispy bottoms, billowy tops
        d = saturate(remap(d, erode, 1.0, 0.0, 1.0));
    }
    return d;
}

float cloudPhase(float cosTheta, float g)
{
    float g2 = g * g;
    return (1.0 - g2) / (4.0 * PI * pow(max(1.0 + g2 - 2.0 * g * cosTheta, 1e-4), 1.5));
}

// Marches the layer along dir from o (up to maxDist m): returns light scattered toward o (physical units) in rgb and
// the layer's transmittance in a. `steps`: primary samples; `lightSteps`: samples toward the sun per primary.
float4 marchClouds(float3 o, float3 dir, float maxDist, int steps, int lightSteps, float jitter, bool detail)
{
    float2 seg = cloudSegment(o, dir, maxDist);
    if (seg.y <= seg.x || frame.weather.x <= 0.001)
        return float4(0.0, 0.0, 0.0, 1.0);
    int li = int(frame.mainLight.x);
    float3 L = frame.lightDir[li].xyz;
    float cosTheta = dot(dir, L);
    // Sky light: the clear sky's average radiance (not the irradiance map: it includes the clouds, a feedback loop
    // that runs away), dimmed as the clouds cover it. Bottoms see less of it. Not scaled by ambient_intensity.
    float3 ambientTop = (skyRadiance(float3(0.0, 1.0, 0.0)) * 2.0 + skyRadiance(float3(0.87, 0.5, 0.0)) +
                         skyRadiance(float3(-0.87, 0.5, 0.0)) + skyRadiance(float3(0.0, 0.5, 0.87)) +
                         skyRadiance(float3(0.0, 0.5, -0.87))) / 6.0;
    ambientTop *= 1.0 - 0.55 * frame.weather.x * frame.weather.x;
    float3 ambientBottom = ambientTop * 0.45;
    float stepLen = (seg.y - seg.x) / float(steps);
    float t = seg.x + stepLen * jitter;
    float T = 1.0;
    float3 S = 0.0;
    float sumT = 0.0, sumTt = 0.0;
    for (int i = 0; i < steps; i++)
    {
        float3 p = o + dir * t;
        float d = cloudDensity(p, detail);
        if (d > 0.002)
        {
            float sigma = d * CLOUD_SIGMA;
            // Optical depth toward the sun: steps that grow (a cone through the cloud).
            float od = 0.0;
            float ls = 40.0;
            float lt = ls * 0.5;
            for (int k = 0; k < lightSteps; k++)
            {
                od += cloudDensity(p + L * lt, false) * CLOUD_SIGMA * ls;
                lt += ls * 0.5;
                ls *= 1.7;
                lt += ls * 0.5;
            }
            float h = saturate((altitudeM(p) - frame.clouds.x) / frame.clouds.y);
            float3 sun = lightAt(li, heightKmAt(float3(0.0, altitudeM(p), 0.0)));
            // Multiple scattering: octaves with less extinction and a flatter phase.
            float ms = 0.0, a = 1.0, b = 1.0, c = 1.0;
            for (int m = 0; m < 4; m++)
            {
                float phase = lerp(cloudPhase(cosTheta, 0.75 * c), cloudPhase(cosTheta, -0.2 * c), 0.3);
                ms += a * phase * exp(-od * b);
                a *= 0.55;
                b *= 0.45;
                c *= 0.5;
            }
            float powder = 1.0 - exp(-sigma * 2.0 * 60.0);
            float3 inscatter = sun * ms * lerp(0.6, 1.0, powder) + lerp(ambientBottom, ambientTop, h) * 0.9;
            // Lightning lights the cloud from inside, strongest low down where the bolts are.
            inscatter += frame.weather.w * float3(0.75, 0.8, 1.0) * 4000.0 * (1.0 - h * 0.7);
            float stepT = exp(-sigma * stepLen);
            S += T * inscatter * (1.0 - stepT); // energy-conserving integration (albedo ~1)
            sumT += T * (1.0 - stepT);
            sumTt += T * (1.0 - stepT) * t;
            T *= stepT;
            if (T < 0.01)
                break;
        }
        t += stepLen;
    }
    // Haze between the viewer and the cloud: fade toward the sky by the cloud's mean distance.
    float meanDist = sumT > 1e-4 ? sumTt / sumT : seg.x;
    float3 air = hazeTransmittance(meanDist * 0.35);
    float3 sky = skyRadiance(dir);
    S = S * air + sky * (1.0 - air) * (1.0 - T);
    // Fade out toward the end of the march (no hard line near the horizon).
    float fade = 1.0 - smoothstep(maxDist * 0.45, maxDist * 0.95, meanDist);
    return float4(S * fade, lerp(1.0, T, fade));
}
