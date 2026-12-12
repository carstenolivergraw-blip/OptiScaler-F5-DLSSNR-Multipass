#include "pch.h"

#include "FinishedFx_Dx12.h"

#include <Config.h>

#include <algorithm>
#include <functional>
#include <cmath>
#include <string>
#include <wrl/client.h>

namespace
{
const char* kCommon = R"(
Texture2D<float4> T0 : register(t0);
Texture2D<float4> T1 : register(t1);
Texture2D<float4> T2 : register(t2);
Texture2D<float4> T3 : register(t3);
Texture2D<float4> T4 : register(t4);              // the finish: DLSS 5's skin mask (D2 = 1), else unused
cbuffer Params : register(b0)
{
    uint W; uint H; uint Flags; uint Pad0;        // Flags: 1 HDR, 2 depth inverted, 4 reset, 8 mask present
    uint RegX; uint RegY; uint RegW; uint RegH;   // depth or motion region in its texture
    float A0; float A1; float A2; float A3;       // per shader
    float B0; float B1; float B2; float B3;
    float C0; float C1; float C2; float C3;
    float D0; float D1; float D2; float D3;
    float E0; float E1; float E2; float E3;
};
float3 Disp(float3 c) { return (Flags & 1u) != 0 ? max(c, 0.0) / (1.0 + max(c, 0.0)) : saturate(c); }
float3 FromDisp(float3 d) { return (Flags & 1u) != 0 ? d / max(1.0 - d, 1e-4) : d; }
float Luma(float3 d) { return dot(d, float3(0.2126, 0.7152, 0.0722)); }
uint2 Reg(float2 uv) { return uint2(RegX, RegY) + min(uint2(uv * float2(RegW, RegH)), uint2(RegW - 1, RegH - 1)); }
// OkLab (Ottosson): a colour space built after how we see, where changing colourfulness keeps the hue
float3 ToOklab(float3 c)
{
    const float l = pow(max(0.4122214708 * c.r + 0.5363325363 * c.g + 0.0514459929 * c.b, 0.0), 1.0 / 3.0);
    const float m = pow(max(0.2119034982 * c.r + 0.6806995451 * c.g + 0.1073969566 * c.b, 0.0), 1.0 / 3.0);
    const float s = pow(max(0.0883024619 * c.r + 0.2817188376 * c.g + 0.6299787005 * c.b, 0.0), 1.0 / 3.0);
    return float3(0.2104542553 * l + 0.7936177850 * m - 0.0040720468 * s,
                  1.9779984951 * l - 2.4285922050 * m + 0.4505937099 * s,
                  0.0259040371 * l + 0.7827717662 * m - 0.8086757660 * s);
}
float3 FromOklab(float3 o)
{
    float l = o.x + 0.3963377774 * o.y + 0.2158037573 * o.z;
    float m = o.x - 0.1055613458 * o.y - 0.0638541728 * o.z;
    float s = o.x - 0.0894841775 * o.y - 1.2914855480 * o.z;
    l = l * l * l;
    m = m * m * m;
    s = s * s * s;
    return float3(4.0767416621 * l - 3.3077115913 * m + 0.2309699292 * s,
                  -1.2684380046 * l + 2.6097574011 * m - 0.3413193965 * s,
                  -0.0041960863 * l - 0.7034186147 * m + 1.7076147010 * s);
}
)";

// Mask in u0 (R32_FLOAT): 1 = HUD. T0 now, T1 one frame ago, T2 motion vectors (A0, A1 their scale to pixels).
const char* kHudLearn = R"(
RWTexture2D<float> Mask : register(u0);
[numthreads(16, 16, 1)]
void CSMain(uint3 id : SV_DispatchThreadID)
{
    if (id.x >= W || id.y >= H) return;
    if ((Flags & 4u) != 0) { Mask[id.xy] = 0.0; return; }
    const float2 uv = (float2(id.xy) + 0.5) / float2(W, H);
    const float2 mv = T2.Load(int3(Reg(uv), 0)).xy * float2(A0, A1);
    const bool moved = length(mv) > 0.75;
    float m = Mask[id.xy];
    if (moved)
    {
        const float3 c = Disp(T0.Load(int3(id.xy, 0)).rgb);
        const float3 d = abs(c - Disp(T1.Load(int3(id.xy, 0)).rgb));
        const bool same = max(d.r, max(d.g, d.b)) < 0.015;
        // HUD has edges (text, icons, frames); a smooth sky or wall that merely looks the same is not HUD
        float edge = 0.0;
        [unroll] for (int i = 0; i < 4; ++i)
        {
            const int2 o = i == 0 ? int2(2, 0) : i == 1 ? int2(-2, 0) : i == 2 ? int2(0, 2) : int2(0, -2);
            const float3 s = Disp(T0.Load(int3(clamp(int2(id.xy) + o, int2(0, 0), int2(W - 1, H - 1)), 0)).rgb);
            edge = max(edge, abs(Luma(s) - Luma(c)));
        }
        const bool hud = same && edge > 0.06;
        m = lerp(m, hud ? 1.0 : 0.0, hud ? 0.06 : 0.25);
    }
    Mask[id.xy] = m;
}
)";

// The mask of a small neighbourhood (thin HUD lines and text edges), softened
const char* kHudWeight = R"(
float HudWeight(uint2 p, Texture2D<float4> mask)
{
    float m = 0.0;
    [unroll] for (int y = -1; y <= 1; ++y)
        [unroll] for (int x = -1; x <= 1; ++x)
            m = max(m, mask.Load(int3(clamp(int2(p) + int2(x, y), int2(0, 0), int2(W - 1, H - 1)), 0)).x);
    return smoothstep(0.35, 0.7, m);
}
)";

// T0 the effect, T1 before it, T2 the mask
const char* kHudRestore = R"(
RWTexture2D<float4> Dst : register(u0);
[numthreads(16, 16, 1)]
void CSMain(uint3 id : SV_DispatchThreadID)
{
    if (id.x >= W || id.y >= H) return;
    const float h = HudWeight(id.xy, T2);
    Dst[id.xy] = lerp(T0.Load(int3(id.xy, 0)), T1.Load(int3(id.xy, 0)), h);
}
)";

// In place: Dst holds the effect and gets the HUD back from T1 (before it) where the mask T2 says so. Every pixel is
// read and written by its own thread only, so no copy is needed.
const char* kHudRestoreInPlace = R"(
RWTexture2D<float4> Dst : register(u0);
[numthreads(16, 16, 1)]
void CSMain(uint3 id : SV_DispatchThreadID)
{
    if (id.x >= W || id.y >= H) return;
    const float h = HudWeight(id.xy, T2);
    if (h <= 0.0) return;
    Dst[id.xy] = lerp(Dst[id.xy], T1.Load(int3(id.xy, 0)), h);
}
)";

// T0 colour, T1 depth, T2 mask. A: haze on, strength, density, -; B: night on, strength, level, -;
// C: halation on, strength, threshold, vignette strength (0 = off)
const char* kRealism = R"(
RWTexture2D<float4> Dst : register(u0);
float DepthNear(float2 uv)
{
    const float d = T1.Load(int3(Reg(uv), 0)).x;
    return (Flags & 2u) != 0 ? d : 1.0 - d; // ~ near / distance
}
[numthreads(16, 16, 1)]
void CSMain(uint3 id : SV_DispatchThreadID)
{
    if (id.x >= W || id.y >= H) return;
    const float4 c4 = T0.Load(int3(id.xy, 0));
    const float2 uv = (float2(id.xy) + 0.5) / float2(W, H);
    float3 d = Disp(c4.rgb);
    const float keep = (Flags & 8u) != 0 ? HudWeight(id.xy, T2) : 0.0; // 1 = HUD: untouched
    const float3 original = d;

    // The sky's colour, from a row high in the picture (haze and wet ground take it)
    float3 skyRow = 0.0;
    if (A0 > 0.5 || E0 > 0.0)
    {
        [unroll] for (int i = 0; i < 8; ++i)
            skyRow += Disp(T0.Load(int3(int((i + 0.5) / 8.0 * W), int(H * 0.12), 0)).rgb);
        skyRow /= 8.0;
    }

    // Wet ground (E0 strength; E1 1 = always, 0 = by the weather): what faces up gets darker, deeper in colour and a
    // faint sheen of the sky, more at a glancing look. The weather is read from the sky: grey, even and colourless
    // means overcast or rain; a blue sky or a sunny one means dry.
    if (E0 > 0.0)
    {
        float weather = 1.0;
        if (E1 < 0.5)
        {
            const float skyL = Luma(skyRow);
            const float skySat = max(skyRow.r, max(skyRow.g, skyRow.b)) - min(skyRow.r, min(skyRow.g, skyRow.b));
            weather = (1.0 - smoothstep(0.05, 0.12, skySat)) * smoothstep(0.2, 0.4, skyL) * (1.0 - smoothstep(0.85, 0.97, skyL));
            if ((Flags & 256u) != 0)
            {
                const float4 sky = T3.Load(int3(3, 0, 0));
                const float4 sc = T3.Load(int3(4, 0, 0));
                const float4 rn = T3.Load(int3(5, 0, 0));
                if (all(isfinite(sky)) && all(isfinite(sc)))
                {
                    // Rain seen falling wets the world and it dries slowly after; a grey sky alone only a little
                    const float wetSeen = (rn.w > 0.5 && all(isfinite(rn))) ? saturate(rn.y) : 0.0;
                    weather = saturate(max(wetSeen, 0.4 * weather) + 0.2 * saturate(sc.z));
                    weather *= 1.0 - saturate(sky.z);                     // indoors: dry floors
                    weather *= 1.0 - 0.8 * saturate(sc.y);                // desert: dry
                }
            }
        }
        const float wc = DepthNear(uv);
        if (wc > 1e-7 && weather > 0.01)
        {
            const float wu = DepthNear(saturate(uv - float2(0.0, 2.0 / H)));
            const float wd = DepthNear(saturate(uv + float2(0.0, 2.0 / H)));
            const float wl = DepthNear(saturate(uv - float2(2.0 / W, 0.0)));
            const float wr = DepthNear(saturate(uv + float2(2.0 / W, 0.0)));
            if (wu > 1e-7 && wd > 1e-7 && wl > 1e-7 && wr > 1e-7)
            {
                // Relative change of distance two pixels up and down: ground gets farther up the screen, a wall
                // facing you hardly changes, an edge jumps
                const float gy = (wc / wu - wc / wd);
                const float gx = abs(wc / wl - wc / wr);
                float up = smoothstep(0.002, 0.008, gy) * (1.0 - smoothstep(0.12, 0.3, gy));
                up *= saturate(1.0 - gx / max(gy, 1e-6) * 0.6);
                const float wet = up * weather * saturate(E0);
                if (wet > 0.001)
                {
                    float3 lin = pow(saturate(d), 2.2) * 0.6;                 // water darkens what it soaks
                    const float ll = Luma(lin);
                    lin = max(ll + (lin - ll) * 1.2, 0.0);                    // and deepens its colour
                    const float glance = smoothstep(0.004, 0.04, gy);
                    lin += pow(saturate(skyRow), 2.2) * (0.02 + 0.1 * glance); // the sky's sheen
                    d = lerp(d, pow(saturate(lin), 1.0 / 2.2), wet);
                }
            }
        }
    }

    // Colour with distance (E2): far hills and forests turn paler and a little blue, as air does to them
    if (E2 > 0.0)
    {
        const float w = DepthNear(uv);
        if (w > 1e-7)
        {
            const float k = exp2(lerp(-19.0, -11.0, saturate(A2)));
            const float f = (1.0 - exp(-k * 0.7 / w)) * saturate(E2);
            float3 lab = ToOklab(pow(saturate(d), 2.2));
            lab.yz *= 1.0 - 0.45 * f;
            lab.z -= 0.022 * f;
            lab.x = lerp(lab.x, max(lab.x, 0.6), 0.2 * f);
            d = pow(saturate(FromOklab(lab)), 1.0 / 2.2);
        }
    }

    // Aerial perspective: toward the sky's colour with distance (the sky itself, at infinity, is left as it is)
    if (A0 > 0.5)
    {
        const float w = DepthNear(uv);
        {
            // The sky counts as the farthest: clouds at its edge get the same haze as the sky beside them
            const float k = exp2(lerp(-19.0, -11.0, saturate(A2)));
            float haze = (1.0 - exp(-k / max(w, 1e-7))) * saturate(A1);
            // Indoors (the scene measure, Flags 256) there is little air between you and the wall
            if ((Flags & 256u) != 0 && A3 > 0.0)
            {
                const float4 sky = T3.Load(int3(3, 0, 0));
                if (sky.w > 0.5 && isfinite(sky.z))
                    haze *= 1.0 - saturate(sky.z) * saturate(A3);
            }
            // The scene: more air over a desert, less in fog (the game has its own) and among trees
            if ((Flags & 256u) != 0 && B3 > 0.0)
            {
                const float4 sc = T3.Load(int3(4, 0, 0));
                if (all(isfinite(sc)))
                    haze *= max(0.0, 1.0 + saturate(B3) * (0.4 * saturate(sc.y) - 0.4 * saturate(sc.z) - 0.2 * saturate(sc.x)));
            }
            const float3 sky = skyRow;
            // Haze is brighter and paler than the distant scene: a light, desaturated version of the sky
            // Half the sky's light, half this pixel made paler: the sky keeps its gradient, far land loses contrast
            const float3 skyHaze = lerp(float3(Luma(sky), Luma(sky), Luma(sky)), sky, 0.6) * 0.9 + 0.05;
            const float3 ownHaze = saturate(lerp(float3(Luma(d), Luma(d), Luma(d)), d, 0.75) * 0.92 + 0.08);
            const float3 hazeColour = lerp(skyHaze, ownHaze, 0.5);
            d = lerp(d, hazeColour, saturate(haze));
        }
    }

    // Night vision: in the dark the eye loses colour and sees a little blue (the Purkinje shift)
    if (B0 > 0.5)
    {
        const float l = Luma(d);
        const float dark = (1.0 - smoothstep(0.0, max(B2, 0.01), l)) * saturate(B1);
        const float3 scotopic = l * float3(0.86, 0.95, 1.18);
        d = lerp(d, scotopic, dark);
    }

    // Halation: a warm glow around bright lights (light scattering in lens and eye)
    if (C0 > 0.5)
    {
        float3 glow = 0.0;
        const float r = H * 0.012;
        const float golden = 2.39996323;
        [loop] for (int i = 0; i < 16; ++i)
        {
            const float rr = sqrt((i + 0.5) / 16.0) * r;
            const float a = i * golden;
            const int2 p = clamp(int2(float2(id.xy) + float2(cos(a), sin(a)) * rr), int2(0, 0), int2(W - 1, H - 1));
            const float3 s = Disp(T0.Load(int3(p, 0)).rgb);
            glow += s * saturate((Luma(s) - C2) / max(1.0 - C2, 0.05));
        }
        glow /= 16.0;
        float glowMul = 1.0;
        if ((Flags & 256u) != 0 && B3 > 0.0)
        {
            const float dusk = T3.Load(int3(4, 0, 0)).w;
            if (isfinite(dusk))
                glowMul += 0.6 * saturate(B3) * saturate(dusk);
        }
        d += glow * float3(1.0, 0.82, 0.62) * saturate(C1) * glowMul;
    }

    // Vignette: a gentle fall of light toward the corners
    if (C3 > 0.0)
    {
        const float2 q = (uv - 0.5) * float2(float(W) / float(H), 1.0);
        const float r2 = dot(q, q) / (0.25 * (float(W) * float(W) / (float(H) * float(H)) + 1.0));
        d *= 1.0 - saturate(C3) * smoothstep(0.15, 1.0, r2);
    }

    d = lerp(saturate(d), original, keep);
    Dst[id.xy] = float4(FromDisp(d), c4.a);
}
)";

// T0 colour, T1 depth, U0 sun (1x1): x, y (uv), strength, valid. Reg = depth region.
const char* kSunFind = R"(
RWTexture2D<float4> Sun : register(u0);
float DepthNear(float2 uv)
{
    const float d = T1.Load(int3(Reg(uv), 0)).x;
    return (Flags & 2u) != 0 ? d : 1.0 - d;
}
[numthreads(1, 1, 1)]
void CSMain(uint3 id : SV_DispatchThreadID)
{
    float2 acc = 0.0;
    float2 acc2 = 0.0;
    float wsum = 0.0;
    float skyLuma = 0.0;
    float skyCount = 0.0;
    float3 colour = 0.0;
    [loop] for (int y = 0; y < 18; ++y)
    {
        [loop] for (int x = 0; x < 32; ++x)
        {
            const float2 uv = (float2(x, y) + 0.5) / float2(32.0, 18.0);
            const float3 c = Disp(T0.Load(int3(int(uv.x * W), int(uv.y * H), 0)).rgb);
            const bool sky = DepthNear(uv) < 1e-6;
            const float l = Luma(c);
            const float w = sky ? pow(saturate((l - 0.8) / 0.2), 3.0) : 0.0;
            if (sky) { skyLuma += l; skyCount += 1.0; }
            acc += uv * w;
            acc2 += uv * uv * w;
            colour += c * w;
            wsum += w;
        }
    }
    // A sun is a small bright spot that stands out of the sky around it; a bright overcast sky is wide and even
    float4 now = float4(0.5, 0.5, 0.0, 0.0);
    if (wsum > 0.05)
    {
        const float2 mean = acc / wsum;
        const float2 var = max(acc2 / wsum - mean * mean, 0.0);
        const float spread = sqrt(var.x + var.y);              // in screen fractions
        const float compact = saturate(1.0 - spread / 0.12);
        const float standOut = skyCount > 0.0 ? saturate((1.0 - skyLuma / skyCount) * 3.0) : 0.0;
        now = float4(mean, saturate(wsum / 6.0) * compact * standOut, 1.0);
    }
    // Follow softly: the position and strength ease toward this frame's, so turning does not make it jump
    const float4 prev = Sun[uint2(0, 0)];
    const bool prevValid = prev.w > 0.5 && all(isfinite(prev));
    float4 o = now;
    if (prevValid && (Flags & 4u) == 0)
    {
        const float k = now.w > 0.5 ? 0.12 : 0.08;
        o.xy = now.w > 0.5 ? lerp(prev.xy, now.xy, k) : prev.xy;
        o.z = lerp(prev.z, now.z, k);
        o.w = o.z > 0.002 ? 1.0 : 0.0;
    }
    Sun[uint2(0, 0)] = o;
}
)";

// Ambient occlusion and god rays as amounts: occlusion 0..1, rays as the light to add. Shared by the full-resolution
// light pass and the half-resolution one. T0 colour, T1 depth, T3 sun.
const char* kLightParts = R"(
float DepthNear(float2 uv)
{
    const float d = T1.Load(int3(Reg(uv), 0)).x;
    return (Flags & 2u) != 0 ? d : 1.0 - d;
}
float Occlusion(float2 uv, float noise)
{
    const float wc = DepthNear(uv);
    if (wc <= 1e-7) return 0.0;
    const float rpx = lerp(0.008, 0.045, saturate(A2)) * H;
    float occ = 0.0;
    [unroll] for (int i = 0; i < 6; ++i)
    {
        const float a = (i + noise) * 0.5235988; // spread over half a turn
        const float r = (0.35 + 0.65 * frac(noise + i * 0.618)) * rpx;
        const float2 o = float2(cos(a), sin(a)) * r / float2(W, H);
        const float w1 = DepthNear(saturate(uv + o));
        const float w2 = DepthNear(saturate(uv - o));
        // relative nearness: (z_c - z_s) / z_c = 1 - w_c / w_s
        const float n1 = w1 > 1e-7 ? 1.0 - wc / w1 : -1.0;
        const float n2 = w2 > 1e-7 ? 1.0 - wc / w2 : -1.0;
        const float n = min(n1, n2);
        occ += saturate(n * 12.0) * (1.0 - smoothstep(0.2, 0.45, max(n1, n2)));
    }
    return occ / 6.0;
}
float Rays(float2 uv, float noise)
{
    const float4 sun = T3.Load(int3(0, 0, 0));
    if (!(sun.w > 0.5 && sun.z > 0.0)) return 0.0;
    const float2 toSun = sun.xy - uv;
    const int steps = 24;
    const float2 stepUv = toSun * lerp(0.3, 1.0, saturate(C2)) / steps;
    float2 p = uv + stepUv * noise;
    float rays = 0.0;
    float decay = 1.0;
    float skySteps = 0.0;
    [loop] for (int i = 0; i < steps; ++i)
    {
        const float3 s = Disp(T0.Load(int3(int(saturate(p.x) * (W - 1)), int(saturate(p.y) * (H - 1)), 0)).rgb);
        const bool sky = DepthNear(saturate(p)) < 1e-6;
        rays += sky ? saturate((Luma(s) - 0.6) / 0.4) * decay : 0.0;
        skySteps += sky ? 1.0 : 0.0;
        decay *= 0.95;
        p += stepUv;
    }
    rays /= steps;
    // Shafts only where light comes through gaps: open sky all the way (or no sky at all) gives none
    const float f = skySteps / steps;
    rays *= saturate(4.0 * f * (1.0 - f));
    // and not on the sky itself, only in the air in front of things
    rays *= lerp(0.15, 1.0, saturate(DepthNear(uv) * 2e5));
    const float dist = length(toSun * float2(float(W) / float(H), 1.0));
    const float fall = saturate(1.0 - dist * 0.8);
    return rays * fall * sun.z * saturate(C1) * 1.5;
}
)";

// Half resolution: one value per 2x2 block. Half (u0): occlusion, rays, depth (DepthNear), -
const char* kLightHalf = R"(
RWTexture2D<float4> Half : register(u0);
[numthreads(16, 16, 1)]
void CSMain(uint3 id : SV_DispatchThreadID)
{
    const uint hw = (W + 1) / 2, hh = (H + 1) / 2;
    if (id.x >= hw || id.y >= hh) return;
    const float2 uv = saturate((float2(id.xy) * 2.0 + 1.0) / float2(W, H));
    const float noise = frac(52.9829189 * frac(dot(float2(id.xy), float2(0.06711056, 0.00583715))));
    const float occ = A0 > 0.5 ? Occlusion(uv, noise) : 0.0;
    const float rays = C0 > 0.5 ? Rays(uv, noise) : 0.0;
    Half[id.xy] = float4(occ, rays, DepthNear(uv), 0.0);
}
)";

// T0 colour, T1 depth, T2 mask, T3 sun (or, Flags 16, the half-resolution occlusion and rays). A: ao on, strength,
// radius, -; B: clarity on, strength, figures only, -; C: rays on, strength, length, -
const char* kLight = R"(
RWTexture2D<float4> Dst : register(u0);
// The half-resolution values at this pixel: the four nearest, each by its distance and by how alike its depth is,
// so a value never bleeds across an edge (a figure against the sky keeps a clean outline)
float2 FromHalf(uint2 px, float wc)
{
    const int hw = int((W + 1) / 2), hh = int((H + 1) / 2);
    const float2 hp = (float2(px) + 0.5) * 0.5 - 0.5;
    const int2 b = int2(floor(hp));
    const float2 f = hp - float2(b);
    float2 sum = 0.0;
    float wsum = 0.0;
    float2 nearest = 0.0;
    float best = -1.0;
    [unroll] for (int y = 0; y <= 1; ++y)
        [unroll] for (int x = 0; x <= 1; ++x)
        {
            const int2 q = clamp(b + int2(x, y), int2(0, 0), int2(hw - 1, hh - 1));
            const float4 s = T3.Load(int3(q, 0));
            const float bw = (x == 1 ? f.x : 1.0 - f.x) * (y == 1 ? f.y : 1.0 - f.y);
            const float rel = abs(s.z - wc) / max(max(s.z, wc), 1e-7);
            const float w = bw * exp(-rel * 24.0) + 1e-6 * bw;
            sum += s.xy * w;
            wsum += w;
            const float like = 1.0 - rel;
            if (like > best) { best = like; nearest = s.xy; }
        }
    return wsum > 1e-5 ? sum / wsum : nearest;
}
// How much of occlusion / contact shade stays: gone with distance (k from the reach slider, 1 - exp(-k / nearness)
// the same curve as the haze) and, by `dark`, in the darkest parts where its grain shows most
float FxFade(float2 uv, float k, float dark, float3 orig)
{
    float f = 1.0;
    if (k > 0.0)
    {
        const float w = DepthNear(uv);
        f *= w > 1e-7 ? exp(-k / w) : 0.0;
    }
    if (dark > 0.0)
        f *= lerp(1.0, smoothstep(0.015, 0.12, Luma(orig)), saturate(dark));
    return f;
}
float SkinWeight(float3 d)
{
    const float y = dot(d, float3(0.299, 0.587, 0.114));
    const float cb = (d.b - y) * 0.564;
    const float cr = (d.r - y) * 0.713;
    const float inCr = smoothstep(0.02, 0.05, cr) * (1.0 - smoothstep(0.16, 0.2, cr));
    const float inCb = smoothstep(-0.16, -0.12, cb) * (1.0 - smoothstep(-0.01, 0.02, cb));
    const float lit = smoothstep(0.12, 0.2, y) * (1.0 - smoothstep(0.92, 0.98, y));
    return inCr * inCb * lit;
}
[numthreads(16, 16, 1)]
void CSMain(uint3 id : SV_DispatchThreadID)
{
    if (id.x >= W || id.y >= H) return;
    const float4 c4 = T0.Load(int3(id.xy, 0));
    const float2 uv = (float2(id.xy) + 0.5) / float2(W, H);
    float3 d = Disp(c4.rgb);
    const float3 original = d;
    const float keep = (Flags & 8u) != 0 ? HudWeight(id.xy, T2) : 0.0;
    const float noise = frac(52.9829189 * frac(dot(float2(id.xy), float2(0.06711056, 0.00583715))));

    // Ambient occlusion (pairs of opposite samples: a crease darkens only where both sides come nearer than the
    // centre, so a plain slope does not grey itself) and god rays; at half resolution when Flags 16 says so
    float2 parts = 0.0;
    if (A0 > 0.5 || C0 > 0.5)
    {
        if ((Flags & 16u) != 0)
            parts = FromHalf(id.xy, DepthNear(uv));
        else
            parts = float2(A0 > 0.5 ? Occlusion(uv, noise) : 0.0, C0 > 0.5 ? Rays(uv, noise) : 0.0);
    }
    if (A0 > 0.5)
        d *= 1.0 - saturate(A1) * parts.x * 0.85 * FxFade(uv, E0, E1, original);

    // Contact shadows (D0 strength, D1 length): where something stands close above a surface, a thin shade beneath
    // it -- feet on the ground, stones in the grass, a cup on a table. A fan of samples opening up the screen: what
    // shades a surface lies above it, a little nearer (touching), not much nearer (something far in front).
    if (D0 > 0.0)
    {
        const float wc = DepthNear(uv);
        if (wc > 1e-7)
        {
            const float rpx = lerp(0.004, 0.016, saturate(D1)) * H;
            float shade = 0.0;
            [unroll] for (int i = 0; i < 8; ++i)
            {
                const float a = -1.5707963 + ((i + noise) / 8.0 - 0.5) * 2.4;
                const float r = (0.25 + 0.75 * frac(noise + i * 0.618)) * rpx;
                const float ws = DepthNear(saturate(uv + float2(cos(a), sin(a)) * r / float2(W, H)));
                const float n = ws > 1e-7 ? 1.0 - wc / ws : -1.0;
                shade += smoothstep(0.003, 0.015, n) * (1.0 - smoothstep(0.05, 0.12, n));
            }
            d *= 1.0 - saturate(D0) * (shade / 8.0) * 0.7 * FxFade(uv, E2, E3, original);
        }
    }

    // Indirect light (A3 strength): colour bounced off lit surfaces nearby at about the same distance, so a sunny
    // meadow tints the shade beside it; strongest in the shade, little on what is bright already
    if (A3 > 0.0)
    {
        const float wc = DepthNear(uv);
        if (wc > 1e-7)
        {
            const float rpx = 0.03 * H;
            float3 bounce = 0.0;
            float wsum = 0.0;
            [unroll] for (int i = 0; i < 8; ++i)
            {
                const float a = (i + noise) * 0.7853982;
                const float r = (0.3 + 0.7 * frac(noise + i * 0.618)) * rpx;
                const float2 suv = saturate(uv + float2(cos(a), sin(a)) * r / float2(W, H));
                const float ws = DepthNear(suv);
                const float rel = ws > 1e-7 ? abs(1.0 - wc / ws) : 1.0;
                const float w = saturate(1.0 - rel / 0.25);
                const float3 s = Disp(T0.Load(int3(int(suv.x * (W - 1)), int(suv.y * (H - 1)), 0)).rgb);
                bounce += s * Luma(s) * w;
                wsum += w;
            }
            bounce /= max(wsum, 1.0);
            const float shade = 1.0 - smoothstep(0.35, 0.85, Luma(d));
            d += bounce * (d + 0.05) * saturate(A3) * 0.6 * shade;
        }
    }

    // Clarity: local contrast of mid-sized detail, strongest in the midtones
    if (B0 > 0.5)
    {
        float3 blur = 0.0;
        [unroll] for (int i = 0; i < 12; ++i)
        {
            const float a = (i + noise) * 2.39996323;
            const float r = (i < 6 ? 5.0 : 11.0) * H / 1080.0;
            const int2 p = clamp(int2(float2(id.xy) + float2(cos(a), sin(a)) * r), int2(0, 0), int2(W - 1, H - 1));
            blur += Disp(T0.Load(int3(p, 0)).rgb);
        }
        blur /= 12.0;
        const float l = Luma(d);
        const float mid = 1.0 - abs(l * 2.0 - 1.0);
        const float where = B2 > 0.5 ? SkinWeight(d) : 1.0;
        d += (Disp(c4.rgb) - blur) * saturate(B1) * mid * where;
    }

    // God rays: marched toward the brightest sky, gathering the bright sky on the way (Rays)
    if (C0 > 0.5)
        d += parts.y * float3(1.0, 0.93, 0.8);

    d = lerp(saturate(d), original, keep);
    Dst[id.xy] = float4(FromDisp(d), c4.a);
}
)";

// Calmer fine detail. T0 now, T1 this pass's last result, T2 motion vectors (A0, A1 their scale; Reg their region),
// T3 HUD mask (Flags 8). A2 shimmer strength (0 off; Flags 4: no history yet), B0 highlight calming strength (0 off).
// Shimmer: fine detail is held over frames where nothing moves, the last result clamped to the neighbourhood now (so
// nothing smears); a lone highlight far brighter than all around it is pulled toward its surroundings.
const char* kStable = R"(
RWTexture2D<float4> Dst : register(u0);
[numthreads(16, 16, 1)]
void CSMain(uint3 id : SV_DispatchThreadID)
{
    if (id.x >= W || id.y >= H) return;
    const float4 c4 = T0.Load(int3(id.xy, 0));
    float3 c = Disp(c4.rgb);
    const float3 original = c;
    float3 mn = c, mx = c, sum = 0.0, around = 0.0;
    [unroll] for (int y = -1; y <= 1; ++y)
        [unroll] for (int x = -1; x <= 1; ++x)
        {
            const float3 s = Disp(T0.Load(int3(clamp(int2(id.xy) + int2(x, y), int2(0, 0), int2(W - 1, H - 1)), 0)).rgb);
            mn = min(mn, s);
            mx = max(mx, s);
            sum += s;
            if (x != 0 || y != 0) around = max(around, s);
        }
    const float3 mean = sum / 9.0;

    if (B0 > 0.0)
    {
        const float l = Luma(c);
        const float la = Luma(around);
        const float lone = saturate((l - la * 1.15 - 0.02) / max(l, 1e-3) * 4.0);
        c = lerp(c, max(around, mean), lone * saturate(B0) * 0.7);
    }

    if (A2 > 0.0 && (Flags & 4u) == 0)
    {
        const float2 uv = (float2(id.xy) + 0.5) / float2(W, H);
        const float2 mvPx = T2.Load(int3(Reg(uv), 0)).xy * float2(A0, A1);
        const float2 puv = uv + mvPx / float2(RegW, RegH);
        if (all(puv >= 0.0) && all(puv <= 1.0) && all(isfinite(puv)))
        {
            const int2 q = clamp(int2(puv * float2(W, H)), int2(0, 0), int2(W - 1, H - 1));
            const float3 h = clamp(Disp(T1.Load(int3(q, 0)).rgb), mn, mx);
            const float detail = saturate(Luma(mx - mn) * 6.0);
            const float still = 1.0 - saturate(length(mvPx) / 1.5);
            c = lerp(c, h, saturate(A2) * 0.75 * still * detail);
        }
    }

    if ((Flags & 8u) != 0)
        c = lerp(c, original, HudWeight(id.xy, T3));
    Dst[id.xy] = float4(FromDisp(saturate(c)), c4.a);
}
)";

// The scene, measured: T0 colour, T1 depth (Flags 128; Reg its region, Flags 2 inverted); U0 (4x1). Texel 0, the eye:
// adapted log2 brightness, the gain now, the brightness now, valid. Texel 1, the tones: the 2% darkest, the 2%
// brightest and the middle (luma), valid; eased over a second or two. Texel 2: the scene's average colour (linear),
// eased over a few seconds. Texel 3: sky share, sky brightness, indoors (0..1, eased), valid. Texel 4: forest, desert,
// fog, dusk. Texel 5: rain, wet level, streak share, valid. Texel 6, a fight: eased 0..1, the change across the
// picture this frame, the share of hit flashes, valid. Texel 7: letterbox bars 0..1 (eased), -, -, valid. Rows 1 to 18 keep this frame's 32x18 brightness grid for the
// next frame's comparison (the texture is 32x19).
// A0 eye strength, A1 eye speed, A2 fight sensitivity; Flags 4 starts over.
const char* kEyeMeasure = R"(
RWTexture2D<float4> Adapt : register(u0);
float DepthNear(float2 uv)
{
    const float d = T1.Load(int3(Reg(uv), 0)).x;
    return (Flags & 2u) != 0 ? d : 1.0 - d;
}
[numthreads(1, 1, 1)]
void CSMain(uint3 id : SV_DispatchThreadID)
{
    float hist[32];
    [unroll] for (int i = 0; i < 32; ++i)
        hist[i] = 0.0;
    float acc = 0.0;
    float n = 0.0;
    float3 colour = 0.0;
    float skyN = 0.0, skyL = 0.0;
    float streakN = 0.0, farN = 0.0;
    float change = 0.0, flashN = 0.0, gridN = 0.0;
    float topDark = 0.0, bottomDark = 0.0, middleLit = 0.0;
    const bool haveDepth = (Flags & 128u) != 0;
    [loop] for (int y = 0; y < 18; ++y)
    {
        [loop] for (int x = 0; x < 32; ++x)
        {
            const float2 uv = (float2(x, y) + 0.5) / float2(32.0, 18.0);
            const float3 c = Disp(T0.Load(int3(int(uv.x * W), int(uv.y * H), 0)).rgb);
            const float l = Luma(c);
            const float2 q = uv - 0.5;
            const float w = 1.0 + 1.5 * saturate(1.0 - dot(q, q) * 4.0); // the middle counts more, as for the eye
            acc += log2(max(l, 1e-3)) * w;
            colour += pow(c, 2.2) * w;
            n += w;
            hist[min(int(saturate(l) * 32.0), 31)] += 1.0;
            // A fight: much of the picture changes from frame to frame, and hits flash bright
            const float4 was = Adapt[uint2(x, y + 1)];
            if (was.w > 0.5 && isfinite(was.x))
            {
                const float dl = l - was.x;
                change += abs(dl);
                flashN += (dl > 0.18 && l > 0.45) ? 1.0 : 0.0;
                gridN += 1.0;
            }
            Adapt[uint2(x, y + 1)] = float4(l, 0.0, 0.0, 1.0);
            // Letterbox (cutscenes): the top and bottom rows black across the width while the middle is lit
            if (y == 0)
                topDark += l < 0.02 ? 1.0 : 0.0;
            if (y == 17)
                bottomDark += l < 0.02 ? 1.0 : 0.0;
            if (y == 9)
                middleLit += l > 0.04 ? 1.0 : 0.0;
            if (haveDepth && DepthNear(uv) < 1e-6)
            {
                skyN += 1.0;
                skyL += l;
            }
            // Rain: thin bright lines running down, seen against the sky and far land (not grass at your feet): a
            // pixel brighter than its left and right but like the ones above and below
            if (haveDepth && DepthNear(uv) < 5e-6)
            {
                [unroll] for (int k = 0; k < 3; ++k)
                {
                    const int2 p = clamp(int2(uv * float2(W, H)) + int2(k * 7 - 7, 0), int2(3, 3), int2(W - 4, H - 4));
                    const float c0 = Luma(Disp(T0.Load(int3(p, 0)).rgb));
                    const float lh = 0.5 * (Luma(Disp(T0.Load(int3(p + int2(-2, 0), 0)).rgb)) + Luma(Disp(T0.Load(int3(p + int2(2, 0), 0)).rgb)));
                    const float lv = 0.5 * (Luma(Disp(T0.Load(int3(p + int2(0, -3), 0)).rgb)) + Luma(Disp(T0.Load(int3(p + int2(0, 3), 0)).rgb)));
                    streakN += (c0 - lh > 0.02 && abs(c0 - lv) < 0.012) ? 1.0 : 0.0;
                    farN += 1.0;
                }
            }
        }
    }
    const float now = acc / n;
    const bool start = (Flags & 4u) != 0;
    const float4 prev = Adapt[uint2(0, 0)];
    const bool ok = prev.w > 0.5 && all(isfinite(prev)) && !start;
    // Flags 512: as the eye does, fast into brightness, slow into the dark
    const float speed = (Flags & 512u) != 0 ? (now > prev.x ? lerp(0.06, 0.25, saturate(A1)) : lerp(0.004, 0.04, saturate(A1)))
                                            : lerp(0.01, 0.12, saturate(A1));
    const float adapted = ok ? lerp(prev.x, now, speed) : now;
    // Still set for the old light: brighter than before dazzles a little, darker than before shows less for a while
    const float gain = exp2(clamp((now - adapted) * saturate(A0) * 0.8, -1.0, 1.0));
    Adapt[uint2(0, 0)] = float4(adapted, gain, now, 1.0);

    const float total = 576.0;
    float cum = 0.0, lo = 0.0, md = 0.5, hi = 1.0;
    bool fl = false, fm = false, fh = false;
    [loop] for (int b = 0; b < 32; ++b)
    {
        const float before = cum;
        cum += hist[b];
        const float inBin = max(hist[b], 1.0);
        if (!fl && cum >= 0.02 * total) { lo = (b + saturate((0.02 * total - before) / inBin)) / 32.0; fl = true; }
        if (!fm && cum >= 0.50 * total) { md = (b + saturate((0.50 * total - before) / inBin)) / 32.0; fm = true; }
        if (!fh && cum >= 0.98 * total) { hi = (b + saturate((0.98 * total - before) / inBin)) / 32.0; fh = true; }
    }
    const float4 pt = Adapt[uint2(1, 0)];
    const bool tok = pt.w > 0.5 && all(isfinite(pt)) && !start;
    Adapt[uint2(1, 0)] = tok ? float4(lerp(pt.xyz, float3(lo, hi, md), 0.03), 1.0) : float4(lo, hi, md, 1.0);

    const float3 avg = colour / n;
    const float4 pc = Adapt[uint2(2, 0)];
    const bool cok = pc.w > 0.5 && all(isfinite(pc)) && !start;
    Adapt[uint2(2, 0)] = cok ? float4(lerp(pc.rgb, avg, 0.01), 1.0) : float4(avg, 1.0);

    // Indoors: no sky in view and dimmer light (a cave, a house); without depth: never
    const float skyShare = skyN / total;
    const float skyLuma = skyN > 0.0 ? skyL / skyN : 0.0;
    const float indoors = haveDepth ? (1.0 - smoothstep(0.01, 0.06, skyShare)) *
                                          lerp(0.6, 1.0, 1.0 - smoothstep(-3.0, -1.0, adapted)) : 0.0;
    const float4 ps = Adapt[uint2(3, 0)];
    const bool sok = ps.w > 0.5 && all(isfinite(ps)) && !start;
    Adapt[uint2(3, 0)] = sok ? float4(lerp(ps.xyz, float3(skyShare, skyLuma, indoors), float3(0.05, 0.05, 0.02)), 1.0)
                             : float4(skyShare, skyLuma, indoors, 1.0);

    // The kind of scene, each 0..1 and eased over a few seconds: forest (green light, little sky), desert (warm,
    // bright, open sky), fog (little contrast), dusk (warm and dimming with sky in view)
    const float g = max(avg.g, 1e-4);
    const float warm = saturate((avg.r - avg.b) / g * 2.0);
    const float fog = saturate((0.5 - (hi - lo)) / 0.3) * smoothstep(-4.0, -2.0, adapted);
    const float forest = saturate((avg.g - max(avg.r, avg.b)) / g * 4.0) * (1.0 - fog);
    const float desert = warm * smoothstep(-3.0, -1.5, adapted) * smoothstep(0.08, 0.25, skyShare) * (1.0 - fog);
    const float dusk = saturate(1.0 - abs(adapted + 3.0) / 1.5) * warm * smoothstep(0.03, 0.1, skyShare);
    const float4 scene = float4(forest, desert, fog, dusk);
    const float4 pk = Adapt[uint2(4, 0)];
    Adapt[uint2(4, 0)] = (all(isfinite(pk)) && !start) ? lerp(pk, scene, 0.02) : scene;

    // Rain and wet ground: x rain now (eased), y how wet the world is (wets in about ten seconds of rain, dries
    // over a minute or two), z the share of streaks seen this frame
    const float streaks = farN > 20.0 ? streakN / farN : 0.0;
    const float rainNow = smoothstep(0.04, 0.14, streaks) * (1.0 - smoothstep(0.02, 0.1, scene.y));
    const float4 pr = Adapt[uint2(5, 0)];
    const bool rok = pr.w > 0.5 && all(isfinite(pr)) && !start;
    const float rain = rok ? lerp(pr.x, rainNow, 0.02) : rainNow;
    const float wetPrev = rok ? pr.y : 0.0;
    const float wetLevel = rain > 0.3 ? min(1.0, wetPrev + 0.004 * rain) : max(0.0, wetPrev - 0.0004);
    Adapt[uint2(5, 0)] = float4(rain, wetLevel, streaks, 1.0);

    // A fight: the change across the picture against a threshold set by the sensitivity, hit flashes counting extra;
    // quick to come, slow to go (the hold on top is the CPU's)
    const float changeNow = gridN > 100.0 ? change / gridN : 0.0;
    const float flashes = gridN > 100.0 ? flashN / gridN : 0.0;
    const float fightLo = lerp(0.09, 0.025, saturate(A2));
    const float fightNow = saturate(smoothstep(fightLo, fightLo * 2.0, changeNow) + flashes * 12.0);
    const float4 pf = Adapt[uint2(6, 0)];
    const bool fok = pf.w > 0.5 && all(isfinite(pf)) && !start;
    const float fight = fok ? lerp(pf.x, fightNow, fightNow > pf.x ? 0.08 : 0.02) : 0.0;
    Adapt[uint2(6, 0)] = float4(fight, changeNow, flashes, 1.0);

    // A cutscene: letterbox bars (subtitles may light part of the bottom one), eased over a few frames
    const float barsNow = (topDark >= 31.0 && bottomDark >= 24.0 && middleLit >= 4.0) ? 1.0 : 0.0;
    const float4 pBars = Adapt[uint2(7, 0)];
    const bool barsOk = pBars.w > 0.5 && all(isfinite(pBars)) && !start;
    Adapt[uint2(7, 0)] = float4(barsOk ? lerp(pBars.x, barsNow, 0.1) : barsNow, 0.0, 0.0, 1.0);
}
)";

// T0 colour, T1 motion vectors (A0, A1 their scale; Reg their region), T2 HUD mask (Flags 8), T3 the scene (4x1).
// A2 motion blur, A3 soft edges; Flags 16 eye adaptation, 32 auto contrast (B0 strength), 64 perception (B1);
// B2 colour adaptation, B3 sky glare, C0 light through skin, C1 indoor mode (0 = off each).
const char* kFinish = R"(
RWTexture2D<float4> Dst : register(u0);
float SkinWeight(float3 d)
{
    const float y = dot(d, float3(0.299, 0.587, 0.114));
    const float cb = (d.b - y) * 0.564;
    const float cr = (d.r - y) * 0.713;
    const float inCr = smoothstep(0.02, 0.05, cr) * (1.0 - smoothstep(0.16, 0.2, cr));
    const float inCb = smoothstep(-0.16, -0.12, cb) * (1.0 - smoothstep(-0.01, 0.02, cb));
    const float lit = smoothstep(0.12, 0.2, y) * (1.0 - smoothstep(0.92, 0.98, y));
    return inCr * inCb * lit;
}
// DLSS 5's own skin mask (T4, D2 = 1), scaled to this picture: 1 = skin
float ModelSkin(int2 p)
{
    uint mw, mh;
    T4.GetDimensions(mw, mh);
    const int2 q = clamp(p, int2(0, 0), int2(W - 1, H - 1));
    const uint2 mp = min(uint2(float2(q) * float2(mw, mh) / float2(W, H)), uint2(mw - 1, mh - 1));
    return saturate(T4.Load(int3(mp, 0)).r);
}
[numthreads(16, 16, 1)]
void CSMain(uint3 id : SV_DispatchThreadID)
{
    if (id.x >= W || id.y >= H) return;
    const float4 c4 = T0.Load(int3(id.xy, 0));
    const float2 uv = (float2(id.xy) + 0.5) / float2(W, H);
    float3 d = Disp(c4.rgb);
    const float3 original = d;
    const float keep = (Flags & 8u) != 0 ? HudWeight(id.xy, T2) : 0.0;
    const bool modelSkin = D2 > 0.5;

    // The scene (4x1 measure) as the steps below use it
    const float4 scene = C2 > 0.0 ? T3.Load(int3(4, 0, 0)) * saturate(C2) : float4(0.0, 0.0, 0.0, 0.0);
    const bool sceneOk = all(isfinite(scene));
    const float fogNow = sceneOk ? saturate(scene.z) : 0.0;

    // Motion blur: along this pixel's own motion, half of it, as a film camera's shutter
    if (A2 > 0.0)
    {
        const float2 mvPx = T1.Load(int3(Reg(uv), 0)).xy * float2(A0, A1);
        float2 v = mvPx / float2(RegW, RegH) * saturate(A2) * 0.5;
        const float len = length(v * float2(W, H));
        if (len > 1.0 && isfinite(len))
        {
            v *= min(1.0, 0.03 * W / len);
            const float noise = frac(52.9829189 * frac(dot(float2(id.xy), float2(0.06711056, 0.00583715))));
            float3 acc = d;
            [unroll] for (int i = 0; i < 8; ++i)
            {
                const float2 p = saturate(uv + v * ((i + noise) / 8.0 - 0.5));
                acc += Disp(T0.Load(int3(int(p.x * (W - 1)), int(p.y * (H - 1)), 0)).rgb);
            }
            d = acc / 9.0;
        }
    }

    // Soft edges: the eye sees sharply only in the middle; toward the corners a very light softness
    if (A3 > 0.0)
    {
        const float2 q = (uv - 0.5) * float2(float(W) / float(H), 1.0);
        const float r = length(q) / length(float2(0.5 * float(W) / float(H), 0.5));
        const float w = smoothstep(0.45, 1.0, r) * saturate(A3);
        if (w > 0.001)
        {
            const float rad = (1.0 + 2.5 * r) * H / 1080.0;
            float3 soft = d;
            [unroll] for (int i = 0; i < 6; ++i)
            {
                const float a = i * 1.0471976;
                const int2 p = clamp(int2(float2(id.xy) + float2(cos(a), sin(a)) * rad), int2(0, 0), int2(W - 1, H - 1));
                soft += Disp(T0.Load(int3(p, 0)).rgb);
            }
            d = lerp(d, soft / 7.0, w * 0.7);
        }
    }

    // What lies around this pixel, far out: for the glare of a bright sky and light coming through skin
    float around = 0.0;
    if (B3 > 0.0 || C0 > 0.0 || D3 > 0.0 || E0 > 0.0)
    {
        const float rad = 0.08 * H;
        [unroll] for (int i = 0; i < 8; ++i)
        {
            const float a = i * 0.7853982 + 0.3;
            const int2 p = clamp(int2(float2(id.xy) + float2(cos(a), sin(a)) * rad), int2(0, 0), int2(W - 1, H - 1));
            around += Luma(Disp(T0.Load(int3(p, 0)).rgb));
        }
        around /= 8.0;
    }

    // Light through skin: with bright light behind, ears, nose and fingers glow a little warm red (on DLSS 5's skin
    // mask when there is one, else by colour)
    if (C0 > 0.0)
    {
        const float skin = modelSkin ? ModelSkin(int2(id.xy)) : SkinWeight(d);
        const float backlit = saturate((around - Luma(d) - 0.05) * 2.0);
        d += skin * backlit * float3(0.85, 0.32, 0.18) * saturate(C0) * 0.35;
    }

    // Light through leaves (D3): with bright light behind, leaves and grass glow a little yellow-green
    if (D3 > 0.0)
    {
        const float mx = max(d.r, max(d.g, d.b));
        const float mn = min(d.r, min(d.g, d.b));
        const float sat = (mx - mn) / max(mx, 1e-3);
        const float leaf = saturate((d.g - max(d.r, d.b)) / max(mx, 1e-3) * 5.0) * smoothstep(0.15, 0.35, sat) *
                           smoothstep(0.05, 0.15, Luma(d));
        const float backlit = saturate((around - Luma(d) - 0.1) * 2.0);
        d += leaf * backlit * float3(0.45, 0.6, 0.12) * saturate(D3) * 0.3;
    }

    // Local eye adaptation (E0): the eye sees into a shade beside bright light, and a bright patch among dark does
    // not blind it -- lifting what is darker than its surroundings, taming what is much brighter
    if (E0 > 0.0)
    {
        const float L = Luma(d);
        const float lift = saturate(around - L - 0.05) * (1.0 - L) * (1.0 - L);
        const float tame = saturate(L - 0.7) * saturate(L - around - 0.1);
        const float k = saturate(E0);
        d = d * (1.0 + lift * 0.9 * k) - d * tame * 0.35 * k;
    }

    // Glare of a bright sky: light scattering in the eye lays a thin veil over what stands against it
    if (B3 > 0.0)
    {
        const float4 sky = T3.Load(int3(3, 0, 0));
        const float desertNow = sceneOk ? saturate(scene.y) : 0.0;
        const float veil = saturate((around - 0.7) / 0.3) * saturate(sky.y) * saturate(B3) * 0.22 * (1.0 + 0.3 * desertNow);
        d += (1.0 - d) * veil * float3(1.0, 0.98, 0.95);
    }

    // Catch light in the eyes (D1, only on DLSS 5's skin mask): a small hole in the skin with skin all round is an
    // eye; its brightest bit, the light the eye already reflects, gets a little brighter
    if (D1 > 0.0 && modelSkin)
    {
        if (ModelSkin(int2(id.xy)) < 0.35)
        {
            float ring = 0.0;
            const float r = max(0.006 * H, 3.0);
            [unroll] for (int i = 0; i < 8; ++i)
            {
                const float a = i * 0.7853982;
                ring += step(0.6, ModelSkin(int2(float2(id.xy) + float2(cos(a), sin(a)) * r)));
            }
            const float hole = saturate((ring - 6.0) / 2.0);
            if (hole > 0.0)
            {
                float mean = 0.0;
                [unroll] for (int j = 0; j < 8; ++j)
                {
                    const float a = j * 0.7853982 + 0.39;
                    const int2 p = clamp(int2(float2(id.xy) + float2(cos(a), sin(a)) * 2.0), int2(0, 0), int2(W - 1, H - 1));
                    mean += Luma(Disp(T0.Load(int3(p, 0)).rgb));
                }
                mean /= 8.0;
                const float peak = saturate((Luma(d) - mean) * 6.0);
                d += (1.0 - d) * peak * hole * saturate(D1) * 0.5;
            }
        }
    }

    // Light of the time of day (D0): a low sun outdoors gives warm golden light with cooler, bluish shade; a bright
    // high sun a clear, neutral, slightly cool light
    if (D0 > 0.0)
    {
        const float4 sc = T3.Load(int3(4, 0, 0));
        const float4 sk = T3.Load(int3(3, 0, 0));
        const float bright0 = T3.Load(int3(0, 0, 0)).x;
        if (all(isfinite(sc)) && all(isfinite(sk)) && isfinite(bright0))
        {
            const float outdoors = 1.0 - saturate(sk.z);
            const float golden = saturate(sc.w) * outdoors * saturate(D0);
            const float noon = saturate((bright0 + 4.0) / 3.5) * (1.0 - saturate(sc.w)) * outdoors * saturate(D0);
            const float L = Luma(d);
            float3 lin = pow(saturate(d), 2.2);
            lin *= lerp(1.0, float3(1.10, 1.0, 0.82), golden * 0.8);
            lin += (1.0 - L) * (1.0 - L) * float3(-0.004, 0.0, 0.012) * golden;
            lin *= lerp(1.0, float3(0.98, 1.0, 1.03), noon * 0.5);
            d = pow(saturate(lin), 1.0 / 2.2);
        }
    }

    // Auto contrast: greyed blacks are taken back, a dull picture without real whites is stretched a little, the
    // middle moves toward a natural middle grey; all of it limited, so it corrects and never restyles
    if ((Flags & 32u) != 0)
    {
        const float4 tn = T3.Load(int3(1, 0, 0));
        if (tn.w > 0.5 && all(isfinite(tn)))
        {
            const float s = saturate(B0) * (1.0 - 0.5 * fogNow); // fog is meant to be soft
            const float a = clamp(tn.x - 0.02, -0.02, 0.06) * s;
            const float b = lerp(1.0, clamp(tn.y + 0.06, 0.8, 1.0), s);
            const float range = max(b - a, 0.5);
            const float L = Luma(d);
            float Ln = saturate((L - a) / range);
            const float mid = clamp((tn.z - a) / range, 0.05, 0.95);
            const float g = clamp(log(0.42) / log(mid), 0.85, 1.18);
            Ln = pow(Ln, lerp(1.0, g, s * 0.5));
            d = L > 1e-3 ? d * (Ln / L) : d + (Ln - L);
            d /= max(1.0, max(d.r, max(d.g, d.b))); // what would clip keeps its hue
        }
    }

    // Perception: in bright light colours look richer and contrast stronger (Hunt, Stevens), in dim light flatter;
    // very bright things lose their colour toward white, as sunlight and fire do. From the measured scene brightness.
    if ((Flags & 64u) != 0)
    {
        const float s = saturate(B1) * (1.0 - 0.4 * fogNow);
        const float scene = T3.Load(int3(0, 0, 0)).x;
        const float bright = isfinite(scene) ? saturate((scene + 4.0) / 3.5) : 0.5;
        float3 lab = ToOklab(pow(saturate(d), 2.2));
        lab.x = 0.55 + (lab.x - 0.55) * lerp(1.0, lerp(0.96, 1.06, bright), s);
        lab.yz *= lerp(1.0, lerp(0.93, 1.07, bright), s);
        lab.yz *= 1.0 - smoothstep(0.82, 1.0, lab.x) * 0.6 * s;
        d = pow(saturate(FromOklab(lab)), 1.0 / 2.2);
    }

    // The scene: in a forest the shade takes on some of the filtered green light; at dusk the light warms a little
    if (C2 > 0.0 && sceneOk)
    {
        const float4 avg = T3.Load(int3(2, 0, 0));
        const float L = Luma(d);
        if (all(isfinite(avg)))
            d += (1.0 - L) * (1.0 - L) * pow(saturate(avg.rgb / max(Luma(avg.rgb), 1e-3) * 0.5), 1.0 / 2.2) * 0.08 * saturate(scene.x);
        const float3 lin = pow(saturate(d), 2.2) * lerp(1.0, float3(1.04, 1.0, 0.94), saturate(scene.w) * 0.6);
        d = pow(saturate(lin), 1.0 / 2.2);
    }

    // Colour adaptation: under torchlight or moonlight the eye takes out part of the light's colour after a while
    if (B2 > 0.0)
    {
        const float4 avg = T3.Load(int3(2, 0, 0));
        if (avg.w > 0.5 && all(isfinite(avg)) && Luma(avg.rgb) > 1e-4)
        {
            const float3 gain = clamp(Luma(avg.rgb) / max(avg.rgb, 1e-4), 0.8, 1.25);
            const float3 lin = pow(saturate(d), 2.2) * lerp(1.0, gain, saturate(B2) * 0.5);
            d = pow(saturate(lin), 1.0 / 2.2);
        }
    }

    // Eye adaptation: the gain worked out from how far the light moved from what the eye is set for; indoors stronger
    if ((Flags & 16u) != 0)
    {
        const float indoors = C1 > 0.0 ? T3.Load(int3(3, 0, 0)).z * saturate(C1) : 0.0;
        const float g = pow(max(T3.Load(int3(0, 0, 0)).y, 1e-3), 1.0 + indoors);
        if (isfinite(g) && g > 0.0)
            d = d * g / (1.0 + (g - 1.0) * d);
    }

    d = lerp(saturate(d), original, keep);
    Dst[id.xy] = float4(FromDisp(d), c4.a);
}
)";

// Sharpening by distance and motion. T0 colour, T1 depth (Reg its region, Flags 2 inverted), T2 motion vectors
// (A0, A1 their scale; C0..C3 their region), T3 HUD mask (Flags 8). A2 strength, A3 by distance (1), B0 by motion (1).
const char* kSharpAdapt = R"(
RWTexture2D<float4> Dst : register(u0);
float DepthNear(float2 uv)
{
    const float d = T1.Load(int3(Reg(uv), 0)).x;
    return (Flags & 2u) != 0 ? d : 1.0 - d;
}
[numthreads(16, 16, 1)]
void CSMain(uint3 id : SV_DispatchThreadID)
{
    if (id.x >= W || id.y >= H) return;
    const float4 c4 = T0.Load(int3(id.xy, 0));
    const float2 uv = (float2(id.xy) + 0.5) / float2(W, H);
    const float3 c = Disp(c4.rgb);
    float3 blur = 0.0;
    [unroll] for (int i = 0; i < 4; ++i)
    {
        const int2 o = i == 0 ? int2(1, 0) : i == 1 ? int2(-1, 0) : i == 2 ? int2(0, 1) : int2(0, -1);
        blur += Disp(T0.Load(int3(clamp(int2(id.xy) + o, int2(0, 0), int2(W - 1, H - 1)), 0)).rgb);
    }
    blur *= 0.25;
    float amount = saturate(A2) * 0.6;
    // Near things sharper, the distance softer (the sky not at all)
    if (A3 > 0.5)
    {
        const float wc = DepthNear(uv);
        amount *= lerp(0.4, 1.3, saturate(sqrt(wc) * 4.0)) * saturate(wc * 2e5);
    }
    // Standing still: more detail; moving: less, so nothing shimmers
    if (B0 > 0.5)
    {
        const uint2 mp = uint2(C0, C1) + min(uint2(uv * float2(C2, C3)), uint2(C2 - 1.0, C3 - 1.0));
        const float motion = length(T2.Load(int3(mp, 0)).xy * float2(A0, A1));
        amount *= lerp(1.25, 0.5, saturate(motion / 4.0));
    }
    float3 o = c + clamp(c - blur, -0.08, 0.08) * amount;
    if ((Flags & 8u) != 0)
        o = lerp(o, c, HudWeight(id.xy, T3));
    Dst[id.xy] = float4(FromDisp(saturate(o)), c4.a);
}
)";

// T0 colour. A: threshold, radius (pixels), frame
const char* kDeband = R"(
RWTexture2D<float4> Dst : register(u0);
float Hash(float2 p) { return frac(sin(dot(p, float2(12.9898, 78.233))) * 43758.5453); }
[numthreads(16, 16, 1)]
void CSMain(uint3 id : SV_DispatchThreadID)
{
    if (id.x >= W || id.y >= H) return;
    const float4 c4 = T0.Load(int3(id.xy, 0));
    const float3 c = Disp(c4.rgb);
    const float h = Hash(float2(id.xy) + A2 * 0.618);
    const float r = A1 * (0.5 + 0.5 * h);
    const float a = h * 6.2831853;
    float3 acc = 0.0;
    bool isFlat = true;
    [unroll] for (int i = 0; i < 4; ++i)
    {
        const float aa = a + i * 1.5707963;
        const int2 p = clamp(int2(float2(id.xy) + float2(cos(aa), sin(aa)) * r), int2(0, 0), int2(W - 1, H - 1));
        const float3 s = Disp(T0.Load(int3(p, 0)).rgb);
        const float3 dd = abs(s - c);
        isFlat = isFlat && max(dd.r, max(dd.g, dd.b)) < A0;
        acc += s;
    }
    float3 o = isFlat ? acc * 0.25 : c;
    // A fine dither, about one step of 8-bit, keeps the smoothed gradient from banding again
    o += (Hash(float2(id.yx) + A2 * 1.37) - 0.5) / 255.0;
    Dst[id.xy] = float4(FromDisp(saturate(o)), c4.a);
}
)";

struct FxConstants
{
    uint32_t W, H, Flags, Pad0;
    uint32_t RegX, RegY, RegW, RegH;
    float A[4];
    float B[4];
    float C[4];
    float D[4];
    float E[4];
    uint32_t Pad[36];
};
static_assert(sizeof(FxConstants) == 256);
} // namespace

FinishedFx_Dx12::FinishedFx_Dx12(std::string InName, ID3D12Device* InDevice) : Shader_Dx12(InName, InDevice)
{
    if (InDevice == nullptr)
        return;
    if (!SetupRootSignature(InDevice, 5, 1, 1))
    {
        LOG_ERROR("[{0}] Failed to setup root signature", _name);
        return;
    }
    _init = InitHeaps(InDevice, _frameHeaps, FINISHEDFX_NUM_OF_HEAPS);
}

FinishedFx_Dx12::~FinishedFx_Dx12()
{
    if (State::Instance().isShuttingDown)
        return;
    DeferredRelease::Release(_hudLearn);
    DeferredRelease::Release(_hudRestore);
    DeferredRelease::Release(_hudRestoreInPlace);
    DeferredRelease::Release(_lightHalf);
    DeferredRelease::Release(_stable);
    DeferredRelease::Release(_eyeMeasure);
    DeferredRelease::Release(_finish);
    DeferredRelease::Release(_sharpAdapt);
    DeferredRelease::Release(_realism);
    DeferredRelease::Release(_sunFind);
    DeferredRelease::Release(_light);
    DeferredRelease::Release(_deband);
    for (int i = 0; i < FINISHEDFX_NUM_OF_HEAPS; i++)
        _frameHeaps[i].ReleaseHeaps();
}

bool FinishedFx_Dx12::Ensure()
{
    if (!_init || _device == nullptr || _failed)
        return false;
    if (_hudLearn && _hudRestore && _hudRestoreInPlace && _realism && _sunFind && _light && _lightHalf && _deband &&
        _stable && _eyeMeasure && _finish && _sharpAdapt)
        return true;
    const auto make = [&](ID3D12PipelineState** pso, const std::string& body, bool lightParts = false)
    {
        const std::string source = std::string(kCommon) + kHudWeight + (lightParts ? kLightParts : "") + body;
        Microsoft::WRL::ComPtr<ID3DBlob> blob;
        blob.Attach(CompileShader(source.c_str(), "CSMain", "cs_5_0"));
        return blob && CreateComputeShader(_device, _rootSignature, pso, blob.Get(), {});
    };
    if (!make(&_hudLearn, kHudLearn) || !make(&_hudRestore, kHudRestore) ||
        !make(&_hudRestoreInPlace, kHudRestoreInPlace) || !make(&_realism, kRealism) || !make(&_sunFind, kSunFind) ||
        !make(&_light, kLight, true) || !make(&_lightHalf, kLightHalf, true) || !make(&_deband, kDeband) ||
        !make(&_stable, kStable) || !make(&_eyeMeasure, kEyeMeasure) || !make(&_finish, kFinish) ||
        !make(&_sharpAdapt, kSharpAdapt))
    {
        LOG_ERROR("[{0}] Realism effects: the shaders could not be made", _name);
        _failed = true;
        return false;
    }
    return true;
}

FrameDescriptorHeap& FinishedFx_Dx12::NextHeap()
{
    _counter = (_counter + 1) % FINISHEDFX_NUM_OF_HEAPS;
    return _frameHeaps[_counter];
}

static void Bind(ID3D12GraphicsCommandList* cmd, ID3D12RootSignature* root, ID3D12PipelineState* pso,
                 FrameDescriptorHeap& heap, uint32_t w, uint32_t h)
{
    ID3D12DescriptorHeap* heaps[] = { heap.GetHeapCSU() };
    cmd->SetDescriptorHeaps(_countof(heaps), heaps);
    cmd->SetComputeRootSignature(root);
    cmd->SetPipelineState(pso);
    cmd->SetComputeRootDescriptorTable(0, heap.GetTableGPUStart());
    cmd->Dispatch((w + 15) / 16, (h + 15) / 16, 1);
}

bool FinishedFx_Dx12::LearnHud(ID3D12GraphicsCommandList* cmd, ID3D12Resource* current, ID3D12Resource* previous,
                               ID3D12Resource* motion, ID3D12Resource* mask, const HudSettings& s)
{
    if (!cmd || !current || !previous || !motion || !mask || !Ensure())
        return false;
    FrameDescriptorHeap& heap = NextHeap();
    CreateShaderResourceView(_device, current, heap.GetSrvCPU(0));
    CreateShaderResourceView(_device, previous, heap.GetSrvCPU(1));
    CreateShaderResourceView(_device, motion, heap.GetSrvCPU(2));
    CreateShaderResourceView(_device, current, heap.GetSrvCPU(3));
    CreateShaderResourceView(_device, current, heap.GetSrvCPU(4));
    CreateUnorderedAccessView(_device, mask, heap.GetUavCPU(0), 0);
    const auto desc = mask->GetDesc();
    const auto md = motion->GetDesc();
    FxConstants c {};
    c.W = (uint32_t) desc.Width;
    c.H = desc.Height;
    c.Flags = (s.isHdr ? 1u : 0u) | (s.reset ? 4u : 0u);
    const bool region = s.motionW > 0 && s.motionH > 0 && s.motionX + s.motionW <= md.Width &&
                        s.motionY + s.motionH <= md.Height;
    c.RegX = region ? s.motionX : 0;
    c.RegY = region ? s.motionY : 0;
    c.RegW = region ? s.motionW : (uint32_t) md.Width;
    c.RegH = region ? s.motionH : md.Height;
    c.A[0] = s.mvScaleX;
    c.A[1] = s.mvScaleY;
    if (!CreateConstantsBuffer(_device, heap, c, heap.GetCbvCPU(0)))
        return false;
    Bind(cmd, _rootSignature, _hudLearn, heap, c.W, c.H);
    return true;
}

bool FinishedFx_Dx12::RestoreHud(ID3D12GraphicsCommandList* cmd, ID3D12Resource* effect, ID3D12Resource* before,
                                 ID3D12Resource* mask, ID3D12Resource* out, bool isHdr)
{
    if (!cmd || !effect || !before || !mask || !out || !Ensure())
        return false;
    FrameDescriptorHeap& heap = NextHeap();
    CreateShaderResourceView(_device, effect, heap.GetSrvCPU(0));
    CreateShaderResourceView(_device, before, heap.GetSrvCPU(1));
    CreateShaderResourceView(_device, mask, heap.GetSrvCPU(2));
    CreateShaderResourceView(_device, effect, heap.GetSrvCPU(3));
    CreateShaderResourceView(_device, effect, heap.GetSrvCPU(4));
    CreateUnorderedAccessView(_device, out, heap.GetUavCPU(0), 0);
    const auto desc = out->GetDesc();
    FxConstants c {};
    c.W = (uint32_t) desc.Width;
    c.H = desc.Height;
    c.Flags = isHdr ? 1u : 0u;
    if (!CreateConstantsBuffer(_device, heap, c, heap.GetCbvCPU(0)))
        return false;
    Bind(cmd, _rootSignature, _hudRestore, heap, c.W, c.H);
    return true;
}

bool FinishedFx_Dx12::RestoreHudInPlace(ID3D12GraphicsCommandList* cmd, ID3D12Resource* effect, ID3D12Resource* before,
                                        ID3D12Resource* mask, bool isHdr)
{
    if (!cmd || !effect || !before || !mask || !Ensure())
        return false;
    FrameDescriptorHeap& heap = NextHeap();
    CreateShaderResourceView(_device, before, heap.GetSrvCPU(0));
    CreateShaderResourceView(_device, before, heap.GetSrvCPU(1));
    CreateShaderResourceView(_device, mask, heap.GetSrvCPU(2));
    CreateShaderResourceView(_device, before, heap.GetSrvCPU(3));
    CreateShaderResourceView(_device, before, heap.GetSrvCPU(4));
    CreateUnorderedAccessView(_device, effect, heap.GetUavCPU(0), 0);
    const auto desc = effect->GetDesc();
    FxConstants c {};
    c.W = (uint32_t) desc.Width;
    c.H = desc.Height;
    c.Flags = isHdr ? 1u : 0u;
    if (!CreateConstantsBuffer(_device, heap, c, heap.GetCbvCPU(0)))
        return false;
    Bind(cmd, _rootSignature, _hudRestoreInPlace, heap, c.W, c.H);
    return true;
}

bool FinishedFx_Dx12::Realism(ID3D12GraphicsCommandList* cmd, ID3D12Resource* in, ID3D12Resource* depth,
                              ID3D12Resource* mask, ID3D12Resource* out, const RealismSettings& s,
                              ID3D12Resource* measure)
{
    if (!cmd || !in || !out || !Ensure())
        return false;
    const bool indoor = measure && (s.indoorStrength > 0.0f || s.sceneStrength > 0.0f || (s.wet && !s.wetAlways));
    FrameDescriptorHeap& heap = NextHeap();
    CreateShaderResourceView(_device, in, heap.GetSrvCPU(0));
    CreateShaderResourceView(_device, depth ? depth : in, heap.GetSrvCPU(1));
    CreateShaderResourceView(_device, mask ? mask : in, heap.GetSrvCPU(2));
    CreateShaderResourceView(_device, indoor ? measure : in, heap.GetSrvCPU(3));
    CreateShaderResourceView(_device, indoor ? measure : in, heap.GetSrvCPU(4));
    CreateUnorderedAccessView(_device, out, heap.GetUavCPU(0), 0);
    const auto desc = out->GetDesc();
    FxConstants c {};
    c.W = (uint32_t) desc.Width;
    c.H = desc.Height;
    const bool haze = s.haze && depth != nullptr;
    c.Flags = (s.isHdr ? 1u : 0u) | (s.depthInverted ? 2u : 0u) | ((s.haveMask && mask) ? 8u : 0u);
    if (depth)
    {
        const auto dd = depth->GetDesc();
        const bool region = s.depthW > 0 && s.depthH > 0 && s.depthX + s.depthW <= dd.Width &&
                            s.depthY + s.depthH <= dd.Height;
        c.RegX = region ? s.depthX : 0;
        c.RegY = region ? s.depthY : 0;
        c.RegW = region ? s.depthW : (uint32_t) dd.Width;
        c.RegH = region ? s.depthH : dd.Height;
    }
    else
    {
        c.RegW = c.W;
        c.RegH = c.H;
    }
    auto clamp01 = [](float v) { return std::isfinite(v) ? std::clamp(v, 0.0f, 1.0f) : 0.0f; };
    c.A[0] = haze ? 1.0f : 0.0f;
    c.A[1] = clamp01(s.hazeStrength);
    c.A[2] = clamp01(s.hazeDistance);
    c.B[0] = s.night ? 1.0f : 0.0f;
    c.B[1] = clamp01(s.nightStrength);
    c.B[2] = std::clamp(std::isfinite(s.nightLevel) ? s.nightLevel : 0.12f, 0.01f, 0.5f);
    c.C[0] = s.halation ? 1.0f : 0.0f;
    c.C[1] = clamp01(s.halationStrength);
    c.C[2] = std::clamp(std::isfinite(s.halationThreshold) ? s.halationThreshold : 0.8f, 0.3f, 0.98f);
    c.C[3] = s.vignette ? clamp01(s.vignetteStrength) : 0.0f;
    c.A[3] = indoor ? clamp01(s.indoorStrength) : 0.0f;
    c.B[3] = indoor ? clamp01(s.sceneStrength) : 0.0f;
    c.Flags |= indoor ? 256u : 0u;
    c.E[0] = (s.wet && depth) ? clamp01(s.wetStrength) : 0.0f;
    c.E[1] = s.wetAlways ? 1.0f : 0.0f;
    c.E[2] = (s.distanceColour && depth) ? clamp01(s.distanceColourStrength) : 0.0f;
    if (!CreateConstantsBuffer(_device, heap, c, heap.GetCbvCPU(0)))
        return false;
    if (indoor)
    {
        const auto toRead = CD3DX12_RESOURCE_BARRIER::Transition(measure, D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
                                                                 D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
        cmd->ResourceBarrier(1, &toRead);
    }
    Bind(cmd, _rootSignature, _realism, heap, c.W, c.H);
    if (indoor)
    {
        const auto back = CD3DX12_RESOURCE_BARRIER::Transition(measure, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE,
                                                               D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        cmd->ResourceBarrier(1, &back);
    }
    return true;
}

bool FinishedFx_Dx12::Light(ID3D12GraphicsCommandList* cmd, ID3D12Resource* in, ID3D12Resource* depth,
                            ID3D12Resource* mask, ID3D12Resource* sun, ID3D12Resource* out, const LightSettings& s,
                            ID3D12Resource* half, const std::function<void()>& afterHalf)
{
    if (!cmd || !in || !out || !Ensure())
        return false;
    const auto desc = out->GetDesc();
    FxConstants c {};
    c.W = (uint32_t) desc.Width;
    c.H = desc.Height;
    c.Flags = (s.isHdr ? 1u : 0u) | (s.depthInverted ? 2u : 0u) | ((s.haveMask && mask) ? 8u : 0u);
    if (depth)
    {
        const auto dd = depth->GetDesc();
        const bool region = s.depthW > 0 && s.depthH > 0 && s.depthX + s.depthW <= dd.Width &&
                            s.depthY + s.depthH <= dd.Height;
        c.RegX = region ? s.depthX : 0;
        c.RegY = region ? s.depthY : 0;
        c.RegW = region ? s.depthW : (uint32_t) dd.Width;
        c.RegH = region ? s.depthH : dd.Height;
    }
    else
    {
        c.RegW = c.W;
        c.RegH = c.H;
    }
    auto clamp01 = [](float v) { return std::isfinite(v) ? std::clamp(v, 0.0f, 1.0f) : 0.0f; };
    const bool rays = s.godRays && depth && sun;
    c.A[0] = (s.ao && depth) ? 1.0f : 0.0f;
    c.A[1] = clamp01(s.aoStrength);
    c.A[2] = clamp01(s.aoRadius);
    c.B[0] = s.clarity ? 1.0f : 0.0f;
    c.B[1] = clamp01(s.clarityStrength);
    c.B[2] = s.clarityFiguresOnly ? 1.0f : 0.0f;
    c.C[0] = rays ? 1.0f : 0.0f;
    c.C[1] = clamp01(s.godRaysStrength);
    c.C[2] = clamp01(s.godRaysLength);
    c.A[3] = (s.indirect && depth) ? clamp01(s.indirectStrength) : 0.0f;
    c.D[0] = (s.contact && depth) ? clamp01(s.contactStrength) : 0.0f;
    c.D[1] = clamp01(s.contactLength);
    // How far occlusion and contact shadows reach (E0, E2: 0 never fades) and how much they let go in the dark (E1, E3)
    auto fadeK = [&](float reach) { return reach >= 0.999f ? 0.0f : std::exp2(-7.0f - 10.0f * clamp01(reach)); };
    c.E[0] = fadeK(s.aoFadeDistance);
    c.E[1] = clamp01(s.aoDarkFade);
    c.E[2] = fadeK(s.contactFadeDistance);
    c.E[3] = clamp01(s.contactDarkFade);

    // Half resolution for occlusion and rays: the half texture must be (W+1)/2 x (H+1)/2, in UNORDERED_ACCESS
    bool useHalf = half != nullptr && depth != nullptr && (c.A[0] > 0.5f || c.C[0] > 0.5f);
    if (useHalf)
    {
        const auto hd = half->GetDesc();
        useHalf = hd.Width == (c.W + 1) / 2 && hd.Height == (c.H + 1) / 2;
    }

    if (rays)
    {
        FrameDescriptorHeap& heap = NextHeap();
        CreateShaderResourceView(_device, in, heap.GetSrvCPU(0));
        CreateShaderResourceView(_device, depth, heap.GetSrvCPU(1));
        CreateShaderResourceView(_device, in, heap.GetSrvCPU(2));
        CreateShaderResourceView(_device, in, heap.GetSrvCPU(3));
        CreateShaderResourceView(_device, in, heap.GetSrvCPU(4));
        CreateUnorderedAccessView(_device, sun, heap.GetUavCPU(0), 0);
        if (!CreateConstantsBuffer(_device, heap, c, heap.GetCbvCPU(0)))
            return false;
        ID3D12DescriptorHeap* heaps[] = { heap.GetHeapCSU() };
        cmd->SetDescriptorHeaps(_countof(heaps), heaps);
        cmd->SetComputeRootSignature(_rootSignature);
        cmd->SetPipelineState(_sunFind);
        cmd->SetComputeRootDescriptorTable(0, heap.GetTableGPUStart());
        cmd->Dispatch(1, 1, 1);
        const auto toRead = CD3DX12_RESOURCE_BARRIER::Transition(sun, D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
                                                                 D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
        cmd->ResourceBarrier(1, &toRead);
    }

    if (useHalf)
    {
        FrameDescriptorHeap& heap = NextHeap();
        CreateShaderResourceView(_device, in, heap.GetSrvCPU(0));
        CreateShaderResourceView(_device, depth, heap.GetSrvCPU(1));
        CreateShaderResourceView(_device, in, heap.GetSrvCPU(2));
        CreateShaderResourceView(_device, rays ? sun : in, heap.GetSrvCPU(3));
        CreateShaderResourceView(_device, rays ? sun : in, heap.GetSrvCPU(4));
        CreateUnorderedAccessView(_device, half, heap.GetUavCPU(0), 0);
        if (CreateConstantsBuffer(_device, heap, c, heap.GetCbvCPU(0)))
        {
            Bind(cmd, _rootSignature, _lightHalf, heap, (c.W + 1) / 2, (c.H + 1) / 2);
            const auto toRead = CD3DX12_RESOURCE_BARRIER::Transition(half, D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
                                                                     D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
            cmd->ResourceBarrier(1, &toRead);
            c.Flags |= 16u;
        }
        else
            useHalf = false;
    }
    if (afterHalf)
        afterHalf();

    FrameDescriptorHeap& heap = NextHeap();
    CreateShaderResourceView(_device, in, heap.GetSrvCPU(0));
    CreateShaderResourceView(_device, depth ? depth : in, heap.GetSrvCPU(1));
    CreateShaderResourceView(_device, mask ? mask : in, heap.GetSrvCPU(2));
    CreateShaderResourceView(_device, useHalf ? half : (rays ? sun : in), heap.GetSrvCPU(3));
    CreateShaderResourceView(_device, useHalf ? half : (rays ? sun : in), heap.GetSrvCPU(4));
    CreateUnorderedAccessView(_device, out, heap.GetUavCPU(0), 0);
    const bool ok = CreateConstantsBuffer(_device, heap, c, heap.GetCbvCPU(0));
    if (ok)
        Bind(cmd, _rootSignature, _light, heap, c.W, c.H);
    if (useHalf)
    {
        const auto back = CD3DX12_RESOURCE_BARRIER::Transition(half, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE,
                                                               D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        cmd->ResourceBarrier(1, &back);
    }
    if (rays)
    {
        const auto back = CD3DX12_RESOURCE_BARRIER::Transition(sun, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE,
                                                               D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        cmd->ResourceBarrier(1, &back);
    }
    return ok;
}

bool FinishedFx_Dx12::Deband(ID3D12GraphicsCommandList* cmd, ID3D12Resource* in, ID3D12Resource* out, float strength,
                             float radius, bool isHdr, unsigned frame)
{
    if (!cmd || !in || !out || !Ensure())
        return false;
    FrameDescriptorHeap& heap = NextHeap();
    CreateShaderResourceView(_device, in, heap.GetSrvCPU(0));
    CreateShaderResourceView(_device, in, heap.GetSrvCPU(1));
    CreateShaderResourceView(_device, in, heap.GetSrvCPU(2));
    CreateShaderResourceView(_device, in, heap.GetSrvCPU(3));
    CreateShaderResourceView(_device, in, heap.GetSrvCPU(4));
    CreateUnorderedAccessView(_device, out, heap.GetUavCPU(0), 0);
    const auto desc = out->GetDesc();
    FxConstants c {};
    c.W = (uint32_t) desc.Width;
    c.H = desc.Height;
    c.Flags = isHdr ? 1u : 0u;
    const float st = std::isfinite(strength) ? std::clamp(strength, 0.0f, 1.0f) : 0.5f;
    const float rd = std::isfinite(radius) ? std::clamp(radius, 0.0f, 1.0f) : 0.5f;
    c.A[0] = 0.003f + st * 0.027f;                         // threshold
    c.A[1] = (4.0f + rd * 20.0f) * (float) c.H / 1080.0f;  // radius in pixels
    c.A[2] = (float) (frame % 64u);
    if (!CreateConstantsBuffer(_device, heap, c, heap.GetCbvCPU(0)))
        return false;
    Bind(cmd, _rootSignature, _deband, heap, c.W, c.H);
    return true;
}

// The region of a motion texture its vectors cover (0 size: all of it)
static void MotionRegion(FxConstants& c, ID3D12Resource* motion, unsigned x, unsigned y, unsigned w, unsigned h)
{
    if (!motion)
    {
        c.RegW = c.W;
        c.RegH = c.H;
        return;
    }
    const auto md = motion->GetDesc();
    const bool region = w > 0 && h > 0 && x + w <= md.Width && y + h <= md.Height;
    c.RegX = region ? x : 0;
    c.RegY = region ? y : 0;
    c.RegW = region ? w : (uint32_t) md.Width;
    c.RegH = region ? h : md.Height;
}

bool FinishedFx_Dx12::Stabilize(ID3D12GraphicsCommandList* cmd, ID3D12Resource* in, ID3D12Resource* history,
                                ID3D12Resource* motion, ID3D12Resource* mask, ID3D12Resource* out,
                                const StableSettings& s)
{
    if (!cmd || !in || !out || !Ensure())
        return false;
    FrameDescriptorHeap& heap = NextHeap();
    const bool shimmer = s.shimmer && history && motion;
    CreateShaderResourceView(_device, in, heap.GetSrvCPU(0));
    CreateShaderResourceView(_device, shimmer ? history : in, heap.GetSrvCPU(1));
    CreateShaderResourceView(_device, shimmer ? motion : in, heap.GetSrvCPU(2));
    CreateShaderResourceView(_device, mask ? mask : in, heap.GetSrvCPU(3));
    CreateShaderResourceView(_device, mask ? mask : in, heap.GetSrvCPU(4));
    CreateUnorderedAccessView(_device, out, heap.GetUavCPU(0), 0);
    const auto desc = out->GetDesc();
    FxConstants c {};
    c.W = (uint32_t) desc.Width;
    c.H = desc.Height;
    c.Flags = (s.isHdr ? 1u : 0u) | (shimmer ? 0u : 4u) | ((s.haveMask && mask) ? 8u : 0u);
    MotionRegion(c, shimmer ? motion : nullptr, s.motionX, s.motionY, s.motionW, s.motionH);
    auto clamp01 = [](float v) { return std::isfinite(v) ? std::clamp(v, 0.0f, 1.0f) : 0.0f; };
    c.A[0] = s.mvScaleX;
    c.A[1] = s.mvScaleY;
    c.A[2] = s.shimmer ? clamp01(s.shimmerStrength) : 0.0f;
    c.B[0] = s.specular ? clamp01(s.specularStrength) : 0.0f;
    if (!CreateConstantsBuffer(_device, heap, c, heap.GetCbvCPU(0)))
        return false;
    Bind(cmd, _rootSignature, _stable, heap, c.W, c.H);
    return true;
}

bool FinishedFx_Dx12::Finish(ID3D12GraphicsCommandList* cmd, ID3D12Resource* in, ID3D12Resource* motion,
                             ID3D12Resource* mask, ID3D12Resource* adapt, ID3D12Resource* out,
                             const FinishSettings& s, ID3D12Resource* depth, ID3D12Resource* skinMask)
{
    if (!cmd || !in || !out || !Ensure())
        return false;
    const auto desc = out->GetDesc();
    auto clamp01 = [](float v) { return std::isfinite(v) ? std::clamp(v, 0.0f, 1.0f) : 0.0f; };
    const bool blur = s.motionBlur && motion;
    const bool eye = s.eye && adapt;
    const bool autoContrast = s.autoContrast && adapt;
    const bool perception = s.perception && adapt;
    const bool colourAdapt = s.colourAdapt && adapt;
    const bool glare = s.skyGlare && adapt && depth;
    const bool indoor = s.indoor && adapt && depth;
    const bool scene = s.scene && adapt;
    const bool dayLight = s.dayLight && adapt;
    const bool sparkle = s.eyeSparkle && skinMask;
    const bool leaves = s.leafLight;
    const bool localAdapt = s.localAdapt;
    const bool measure = eye || autoContrast || perception || colourAdapt || glare || indoor || scene || dayLight ||
                         (s.autoMeasure && adapt);
    const bool softEdges = s.softEdges;
    const bool skinLight = s.skinLight;
    if (!blur && !measure && !softEdges && !skinLight && !sparkle && !leaves && !localAdapt)
        return false;

    FxConstants c {};
    c.W = (uint32_t) desc.Width;
    c.H = desc.Height;
    c.Flags = (s.isHdr ? 1u : 0u) | ((s.haveMask && mask) ? 8u : 0u) | (eye ? 16u : 0u) |
              (autoContrast ? 32u : 0u) | (perception ? 64u : 0u);
    MotionRegion(c, blur ? motion : nullptr, s.motionX, s.motionY, s.motionW, s.motionH);
    c.A[0] = s.mvScaleX;
    c.A[1] = s.mvScaleY;
    c.A[2] = blur ? clamp01(s.motionBlurStrength) : 0.0f;
    c.A[3] = softEdges ? clamp01(s.softEdgesStrength) : 0.0f;
    c.B[0] = clamp01(s.autoContrastStrength);
    c.B[1] = clamp01(s.perceptionStrength);
    c.B[2] = colourAdapt ? clamp01(s.colourAdaptStrength) : 0.0f;
    c.B[3] = glare ? clamp01(s.skyGlareStrength) : 0.0f;
    c.C[0] = skinLight ? clamp01(s.skinLightStrength) : 0.0f;
    c.C[1] = indoor ? clamp01(s.indoorStrength) : 0.0f;
    c.C[2] = scene ? clamp01(s.sceneStrength) : 0.0f;
    c.D[0] = dayLight ? clamp01(s.dayLightStrength) : 0.0f;
    c.D[1] = sparkle ? clamp01(s.eyeSparkleStrength) : 0.0f;
    c.D[2] = skinMask ? 1.0f : 0.0f;
    c.D[3] = leaves ? clamp01(s.leafLightStrength) : 0.0f;
    c.E[0] = localAdapt ? clamp01(s.localAdaptStrength) : 0.0f;

    if (measure)
    {
        FxConstants e = c;
        e.Flags = (s.isHdr ? 1u : 0u) | (s.eyeReset ? 4u : 0u) | (s.depthInverted ? 2u : 0u) | (depth ? 128u : 0u) |
                  (s.eyeNatural ? 512u : 0u);
        if (depth)
        {
            const auto dd = depth->GetDesc();
            const bool region = s.depthW > 0 && s.depthH > 0 && s.depthX + s.depthW <= dd.Width &&
                                s.depthY + s.depthH <= dd.Height;
            e.RegX = region ? s.depthX : 0;
            e.RegY = region ? s.depthY : 0;
            e.RegW = region ? s.depthW : (uint32_t) dd.Width;
            e.RegH = region ? s.depthH : dd.Height;
        }
        e.A[0] = clamp01(s.eyeStrength);
        e.A[1] = clamp01(s.eyeSpeed);
        e.A[2] = clamp01(s.fightSensitivity);
        FrameDescriptorHeap& heap = NextHeap();
        CreateShaderResourceView(_device, in, heap.GetSrvCPU(0));
        CreateShaderResourceView(_device, depth ? depth : in, heap.GetSrvCPU(1));
        CreateShaderResourceView(_device, in, heap.GetSrvCPU(2));
        CreateShaderResourceView(_device, in, heap.GetSrvCPU(3));
        CreateShaderResourceView(_device, in, heap.GetSrvCPU(4));
        CreateUnorderedAccessView(_device, adapt, heap.GetUavCPU(0), 0);
        if (!CreateConstantsBuffer(_device, heap, e, heap.GetCbvCPU(0)))
            return false;
        ID3D12DescriptorHeap* heaps[] = { heap.GetHeapCSU() };
        cmd->SetDescriptorHeaps(_countof(heaps), heaps);
        cmd->SetComputeRootSignature(_rootSignature);
        cmd->SetPipelineState(_eyeMeasure);
        cmd->SetComputeRootDescriptorTable(0, heap.GetTableGPUStart());
        cmd->Dispatch(1, 1, 1);
        const auto toRead = CD3DX12_RESOURCE_BARRIER::Transition(adapt, D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
                                                                 D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
        cmd->ResourceBarrier(1, &toRead);
    }

    FrameDescriptorHeap& heap = NextHeap();
    CreateShaderResourceView(_device, in, heap.GetSrvCPU(0));
    CreateShaderResourceView(_device, blur ? motion : in, heap.GetSrvCPU(1));
    CreateShaderResourceView(_device, mask ? mask : in, heap.GetSrvCPU(2));
    CreateShaderResourceView(_device, measure ? adapt : in, heap.GetSrvCPU(3));
    CreateShaderResourceView(_device, skinMask ? skinMask : in, heap.GetSrvCPU(4));
    CreateUnorderedAccessView(_device, out, heap.GetUavCPU(0), 0);
    const bool ok = CreateConstantsBuffer(_device, heap, c, heap.GetCbvCPU(0));
    if (ok)
        Bind(cmd, _rootSignature, _finish, heap, c.W, c.H);
    if (measure)
    {
        const auto back = CD3DX12_RESOURCE_BARRIER::Transition(adapt, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE,
                                                               D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        cmd->ResourceBarrier(1, &back);
    }
    return ok;
}

bool FinishedFx_Dx12::SharpAdapt(ID3D12GraphicsCommandList* cmd, ID3D12Resource* in, ID3D12Resource* depth,
                                 ID3D12Resource* motion, ID3D12Resource* mask, ID3D12Resource* out,
                                 const SharpSettings& s)
{
    const bool byDistance = s.byDistance && depth;
    const bool byMotion = s.byMotion && motion;
    if (!cmd || !in || !out || (!byDistance && !byMotion) || !Ensure())
        return false;
    FrameDescriptorHeap& heap = NextHeap();
    CreateShaderResourceView(_device, in, heap.GetSrvCPU(0));
    CreateShaderResourceView(_device, byDistance ? depth : in, heap.GetSrvCPU(1));
    CreateShaderResourceView(_device, byMotion ? motion : in, heap.GetSrvCPU(2));
    CreateShaderResourceView(_device, mask ? mask : in, heap.GetSrvCPU(3));
    CreateShaderResourceView(_device, mask ? mask : in, heap.GetSrvCPU(4));
    CreateUnorderedAccessView(_device, out, heap.GetUavCPU(0), 0);
    const auto desc = out->GetDesc();
    FxConstants c {};
    c.W = (uint32_t) desc.Width;
    c.H = desc.Height;
    c.Flags = (s.isHdr ? 1u : 0u) | (s.depthInverted ? 2u : 0u) | ((s.haveMask && mask) ? 8u : 0u);
    if (byDistance)
    {
        const auto dd = depth->GetDesc();
        const bool region = s.depthW > 0 && s.depthH > 0 && s.depthX + s.depthW <= dd.Width &&
                            s.depthY + s.depthH <= dd.Height;
        c.RegX = region ? s.depthX : 0;
        c.RegY = region ? s.depthY : 0;
        c.RegW = region ? s.depthW : (uint32_t) dd.Width;
        c.RegH = region ? s.depthH : dd.Height;
    }
    else
    {
        c.RegW = c.W;
        c.RegH = c.H;
    }
    if (byMotion)
    {
        FxConstants m = c;
        MotionRegion(m, motion, s.motionX, s.motionY, s.motionW, s.motionH);
        c.C[0] = (float) m.RegX;
        c.C[1] = (float) m.RegY;
        c.C[2] = (float) m.RegW;
        c.C[3] = (float) m.RegH;
    }
    else
    {
        c.C[2] = 1.0f;
        c.C[3] = 1.0f;
    }
    auto clamp01 = [](float v) { return std::isfinite(v) ? std::clamp(v, 0.0f, 1.0f) : 0.0f; };
    c.A[0] = s.mvScaleX;
    c.A[1] = s.mvScaleY;
    c.A[2] = clamp01(s.strength);
    c.A[3] = byDistance ? 1.0f : 0.0f;
    c.B[0] = byMotion ? 1.0f : 0.0f;
    if (!CreateConstantsBuffer(_device, heap, c, heap.GetCbvCPU(0)))
        return false;
    Bind(cmd, _rootSignature, _sharpAdapt, heap, c.W, c.H);
    return true;
}
