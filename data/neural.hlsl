// SPDX-License-Identifier: GPL-3.0-only
// Linear premultiplied OBS -> straight sRGB (SDR) or log-sRGB (HDR Scheme B) proxy
// -> signed residual controls -> optional temporal AF -> linear premultiplied output.
// The exact quantized proxy is the residual baseline. No CPU image transfer.
cbuffer Parameters : register(b0) {
    uint2 sourceExtent;
    uint2 inferenceExtent;
    uint2 flowExtent;
    uint2 flowColorExtent;
    uint flowGrid;
    float flowDivisor;
    uint stageMode;
    uint view;
    float mix;
    float strength;
    float chroma;
    float lightness;
    float darken;
    float brighten;
    float hue;
    float darkProtect;
    float brightProtect;
    float compression;
    float lowGain;
    float highGain;
    uint debugView;
    uint afMode;
    float afWeight;
    float appearWeight;
    uint validHistory;
    uint validMotion;
    float testDelta;
    uint recoveryFlags;
    float midtone;
    float chromaProtection;
    uint residualReuse;
    uint residualAge;
    // v0.4.0 Native HDR Scheme B parameters (offset 144..175, total 176 bytes).
    // hdr bit 0: HDR enabled; bit 1: reduced-res proxy-space delta (deltaProxy).
    uint hdr;
    float hdrWhiteScale;
    float invHdrWhiteScale;
    float hdrPeakScale;
    float hdrHiEnd;
    float hdrShoulder;
    float hdrLogPeakDenom;
    float hdrInvLogPeakDenom;
};
#ifdef VERIFY_INPUT
Texture2D<float4> NewInput : register(t0);
Texture2D<float4> CachedInput : register(t1);
RWTexture2D<uint> Changed : register(u0);
groupshared uint GroupChanged;
[numthreads(1,1,1)]
void ClearChanged(uint3 id : SV_DispatchThreadID) { Changed[uint2(0,0)] = 0; }
[numthreads(8,8,1)]
void CompareInput(uint3 id : SV_DispatchThreadID, uint lane : SV_GroupIndex) {
    if (lane == 0) GroupChanged = 0;
    GroupMemoryBarrierWithGroupSync();
    if (all(id.xy < sourceExtent) && Changed[uint2(0,0)] == 0) {
        if (any(asuint(NewInput.Load(int3(id.xy,0))) != asuint(CachedInput.Load(int3(id.xy,0)))))
            InterlockedOr(GroupChanged, 1);
    }
    GroupMemoryBarrierWithGroupSync();
    if (lane == 0 && GroupChanged != 0) InterlockedOr(Changed[uint2(0,0)], 1);
}
#else
Texture2D<float4> T0 : register(t0);
Texture2D<float4> T1 : register(t1);
Texture2D<float4> T2 : register(t2);
Texture2D<float4> T3 : register(t3);
Texture2D<float4> T4 : register(t4);
Texture2D<float4> T5 : register(t5);
Texture2D<int2> SparseFlow : register(t6);
Texture2D<float2> FloatFlow : register(t7);
Buffer<float> LanczosLut : register(t8);
RWTexture2D<float4> U0 : register(u0);
RWTexture2D<float4> U1 : register(u1);
RWTexture2D<float2> U2 : register(u2);
RWTexture2D<float> U3 : register(u3);
SamplerState linearClamp : register(s0);

float decodeSrgbScalar(float v) {
    v = saturate(v);
    return v <= .04045 ? v / 12.92 : pow(max((v + .055) / 1.055, 0.0), 2.4);
}
float encodeSrgbScalar(float v) {
    v = saturate(v);
    return v <= .0031308 ? 12.92 * v : 1.055 * pow(max(v, 0.0), 1.0 / 2.4) - .055;
}
float3 decode(float3 c) {
    return float3(c.r <= .04045 ? c.r / 12.92 : pow(max((c.r + .055) / 1.055, 0.0), 2.4),
                  c.g <= .04045 ? c.g / 12.92 : pow(max((c.g + .055) / 1.055, 0.0), 2.4),
                  c.b <= .04045 ? c.b / 12.92 : pow(max((c.b + .055) / 1.055, 0.0), 2.4));
}
float3 encode(float3 c) {
    c = max(c, 0);
    return float3(c.r <= .0031308 ? 12.92 * c.r : 1.055 * pow(max(c.r, 0.0), 1.0 / 2.4) - .055,
                  c.g <= .0031308 ? 12.92 * c.g : 1.055 * pow(max(c.g, 0.0), 1.0 / 2.4) - .055,
                  c.b <= .0031308 ? 12.92 * c.b : 1.055 * pow(max(c.b, 0.0), 1.0 / 2.4) - .055);
}
float3 encodeProxyNormalized(float3 normLinear) {
    float peak = max(hdrPeakScale, 1.0);
    float shoulder = max(hdrShoulder, 0.001);
    float logDenom = hdrLogPeakDenom > 0.0 ? hdrLogPeakDenom : log(1.0 + peak / shoulder);
    float invLogDenom = hdrInvLogPeakDenom > 0.0 ? hdrInvLogPeakDenom : (logDenom > 0.0 ? rcp(logDenom) : 0.0);
    float3 safe = float3(
        isfinite(normLinear.r) ? normLinear.r : 0.0,
        isfinite(normLinear.g) ? normLinear.g : 0.0,
        isfinite(normLinear.b) ? normLinear.b : 0.0);
    float3 clamped = clamp(safe, 0.0, peak);
    float3 mapped = saturate(log(1.0 + clamped / shoulder) * invLogDenom);
    return float3(encodeSrgbScalar(mapped.r), encodeSrgbScalar(mapped.g), encodeSrgbScalar(mapped.b));
}
float3 encodeHdrProxy(float3 linearRgb) {
    float invScale = invHdrWhiteScale > 0.0 ? invHdrWhiteScale : 1.0;
    return encodeProxyNormalized(linearRgb * invScale);
}
float3 decodeProxyNormalized(float3 proxy) {
    float peak = max(hdrPeakScale, 1.0);
    float shoulder = max(hdrShoulder, 0.001);
    float logDenom = hdrLogPeakDenom > 0.0 ? hdrLogPeakDenom : log(1.0 + peak / shoulder);
    float3 mapped = float3(decodeSrgbScalar(proxy.r), decodeSrgbScalar(proxy.g), decodeSrgbScalar(proxy.b));
    float3 normLinear = shoulder * (exp(mapped * logDenom) - 1.0);
    return min(max(normLinear, 0.0), peak);
}
float3 decodeHdrProxy(float3 proxy) {
    float whiteScale = hdrWhiteScale > 0.0 ? hdrWhiteScale : 1.0;
    return decodeProxyNormalized(proxy) * whiteScale;
}
float3 straight(float4 c) { return c.a > 1e-6 ? c.rgb / c.a : 0; }
// Bjorn Ottosson's public-domain Oklab matrices.
float3 toLab(float3 c) {
    float3 l = float3(dot(c, float3(.4122214708, .5363325363, .0514459929)),
        dot(c, float3(.2119034982, .6806995451, .1073969566)),
        dot(c, float3(.0883024619, .2817188376, .6299787005)));
    l = sign(l) * pow(abs(l), 1.0 / 3.0);
    return float3(dot(l, float3(.2104542553, .793617785, -.0040720468)),
        dot(l, float3(1.9779984951, -2.428592205, .4505937099)),
        dot(l, float3(.0259040371, .7827717662, -.808675766)));
}
float3 fromLab(float3 c) {
    float3 l = float3(c.x + .3963377774 * c.y + .2158037573 * c.z,
        c.x - .1055613458 * c.y - .0638541728 * c.z, c.x - .0894841775 * c.y - 1.291485548 * c.z);
    l = l * l * l;
    return float3(dot(l, float3(4.0767416621, -3.3077115913, .2309699292)),
        dot(l, float3(-1.2684380046, 2.6097574011, -.3413193965)),
        dot(l, float3(-.0041960863, -.7034186147, 1.707614701)));
}
bool neutralLabControls() {
    return chroma == 1 && lightness == 1 && darken == 1 && brighten == 1 &&
        midtone == 1 && hue == 0 && darkProtect == 0 && brightProtect == 0 &&
        chromaProtection == 0 && compression == 0;
}
float3 controlled(float3 o, float3 residual, bool isHdr, out float4 metrics) {
    float3 delta = residual * strength;
    metrics = float4(0, 1, 1, 1);
    if (!all(isfinite(delta))) return 0;
    if (strength == 0 || all(delta == 0)) return 0;
    if (neutralLabControls()) return delta;
    float3 originalLab = toLab(o);
    float3 d = toLab(o + delta) - originalLab;
    float lScale = isHdr ? max(originalLab.x, 1.0) : 1.0;
    d.x = (min(d.x, 0) * darken + max(d.x, 0) * brighten) * lightness;
    float shadow = 1 - smoothstep(.08, .35, originalLab.x);
    float hiStart = isHdr ? .85 : .72;
    float hiEnd = isHdr ? (hdrHiEnd > 0.0 ? hdrHiEnd : max(pow(max(hdrPeakScale, 1.5), 1.0 / 3.0), 1.35)) : .98;
    float highlight = smoothstep(hiStart, hiEnd, originalLab.x);
    float midZone = max(1 - shadow - highlight, 0.0);
    d.x *= 1 + (midtone - 1) * midZone;
    d.yz *= chroma;
    [branch] if (hue > 0) {
        float c = length(originalLab.yz);
        float2 direction = originalLab.yz / max(c, 1e-12);
        float2 candidate = originalLab.yz + d.yz;
        d.yz = lerp(candidate, direction * max(dot(candidate, direction), 0),
                    hue * smoothstep(0, .02 * lScale, c)) - originalLab.yz;
    }
    d.yz *= 1 - saturate(chromaProtection);
    float dark = darkProtect * shadow;
    float bright = brightProtect * highlight;
    // These textures and the available outward headroom are linear RGB.
    [branch] if (brightProtect > 0 && highlight > 0) {
        float peakRgb = isHdr ? max(hdrPeakScale, 1.0) : 1.0;
        float3 outward = max(fromLab(originalLab + d) - o, 0);
        float3 headroom = outward / (max(peakRgb - o, 0) + 1e-4);
        bright *= lerp(.5, 1, smoothstep(0, .02 * lScale, d.x));
        bright = max(bright, brightProtect * highlight * smoothstep(.5, 2, max(headroom.r, max(headroom.g, headroom.b))));
    }
    metrics.y = (1 - dark) * (1 - bright);
    d *= metrics.y;
    float knee = .04 * lScale;
    float magnitude = length(d), excess = max(magnitude - knee, 0);
    float compressed = knee + excess / (1 + excess / (.12 * lScale));
    metrics.z = magnitude > knee ? lerp(1, compressed / max(magnitude, 1e-12), compression) : 1;
    d *= metrics.z;
    metrics.x = d.x;
    if (all(d == 0)) return 0;
    // Keep signed, out-of-gamut corrections through interpolation and AF.
    return fromLab(originalLab + d) - o;
}

float sinc(float x) {
    if (abs(x) < 1e-5) return 1.0;
    x *= 3.14159265358979323846;
    return sin(x) / x;
}
float lanczos2Weight(float x, uint lutSize) {
    float ax = abs(x);
    if (ax >= 2.0) return 0.0;
    if (lutSize >= 2) {
        float pos = ax * (0.5 * float(lutSize - 1));
        uint idx = min(uint(pos), lutSize - 2);
        return lerp(LanczosLut.Load(idx), LanczosLut.Load(idx + 1), pos - float(idx));
    }
    return sinc(ax) * sinc(ax * 0.5);
}
[numthreads(8,8,1)]
void Proxy(uint3 id : SV_DispatchThreadID) {
    if (any(id.xy >= inferenceExtent)) return;
    float4 c = all(sourceExtent == inferenceExtent)
        ? T0.Load(int3(id.xy, 0))
        : T0.SampleLevel(linearClamp, (id.xy + .5) / float2(inferenceExtent), 0);
    if (!all(isfinite(c))) { U0[id.xy] = float4(0, 0, 0, 1); return; }
    float3 rgb = straight(c);
    float3 encoded = (hdr & 1u) != 0 ? encodeHdrProxy(rgb) : saturate(encode(rgb));
    U0[id.xy] = float4(encoded, 1);
}
[numthreads(8,8,1)]
void ProxyVertical(uint3 id : SV_DispatchThreadID) {
    if (id.x >= sourceExtent.x || id.y >= inferenceExtent.y) return;
    uint lutSize = 0;
    LanczosLut.GetDimensions(lutSize);
    const bool isHdr = (hdr & 1u) != 0;
    float scale = float(inferenceExtent.y) / float(sourceExtent.y);
    float position = (float(id.y) + 0.5) / scale - 0.5;
    float support = 2.0 / scale;
    int first = int(ceil(position - support));
    int last = int(floor(position + support));
    float4 total = 0.0;
    float totalWeight = 0.0;
    [loop] for (int y = first; y <= last; ++y) {
        float w = lanczos2Weight((float(y) - position) * scale, lutSize);
        float4 s = T0.Load(int3(id.x, clamp(y, 0, int(sourceExtent.y) - 1), 0));
        if (!all(isfinite(s))) s = 0;
        if (isHdr) {
            float a = saturate(s.a);
            s = float4(encodeHdrProxy(straight(s)) * a, a);
        }
        total += s * w;
        totalWeight += w;
    }
    U0[id.xy] = total / (abs(totalWeight) > 1e-6 ? totalWeight : 1.0);
}
[numthreads(8,8,1)]
void ProxyHorizontal(uint3 id : SV_DispatchThreadID) {
    if (any(id.xy >= inferenceExtent)) return;
    uint lutSize = 0;
    LanczosLut.GetDimensions(lutSize);
    const bool isHdr = (hdr & 1u) != 0;
    float scale = float(inferenceExtent.x) / float(sourceExtent.x);
    float position = (float(id.x) + 0.5) / scale - 0.5;
    float support = 2.0 / scale;
    int first = int(ceil(position - support));
    int last = int(floor(position + support));
    float4 total = 0.0;
    float totalWeight = 0.0;
    [loop] for (int x = first; x <= last; ++x) {
        float w = lanczos2Weight((float(x) - position) * scale, lutSize);
        total += T0.Load(int3(clamp(x, 0, int(sourceExtent.x) - 1), id.y, 0)) * w;
        totalWeight += w;
    }
    float4 res = total / (abs(totalWeight) > 1e-6 ? totalWeight : 1.0);
    if (!all(isfinite(res))) { U0[id.xy] = float4(0, 0, 0, 1.0); return; }
    float3 rgb = straight(res);
    rgb = isHdr ? saturate(rgb) : saturate(encode(rgb));
    U0[id.xy] = float4(rgb, 1.0);
}
[numthreads(8,8,1)]
void ModelTest(uint3 id : SV_DispatchThreadID) {
    if (any(id.xy >= inferenceExtent)) return;
    float4 c = T0.Load(int3(id.xy, 0));
    U0[id.xy] = float4(saturate(c.rgb + testDelta), 1);
}

groupshared float3 DetailTileO[100];
groupshared float3 DetailTileN[100];
void LoadDetailTileSample(uint idx, int2 tileOrigin, bool isHdr) {
    uint ty = idx / 10;
    uint tx = idx % 10;
    int2 q = clamp(tileOrigin + int2(tx, ty), int2(0, 0), int2(inferenceExtent) - 1);
    float3 rawO = T0.Load(int3(q, 0)).rgb;
    float3 rawN = T1.Load(int3(q, 0)).rgb;
    DetailTileO[idx] = isHdr ? decodeProxyNormalized(rawO) : decode(rawO);
    DetailTileN[idx] = isHdr ? decodeProxyNormalized(rawN) : decode(rawN);
}
float3 detailGuide(float3 c, bool isHdr) {
    return isHdr ? c / (1.0 + abs(c)) : c;
}
[numthreads(8,8,1)]
void Delta(uint3 id : SV_DispatchThreadID, uint3 group : SV_GroupID, uint lane : SV_GroupIndex) {
    const bool isHdr = (hdr & 1u) != 0;
    const bool useBands = (lowGain != 1 || highGain != 1);
    if (useBands) {
        int2 tileOrigin = int2(group.xy * 8) - 1;
        LoadDetailTileSample(lane, tileOrigin, isHdr);
        if (lane < 36) LoadDetailTileSample(lane + 64, tileOrigin, isHdr);
        GroupMemoryBarrierWithGroupSync();
    }
    if (any(id.xy >= inferenceExtent)) return;
    uint2 local = uint2(lane % 8, lane / 8);
    float3 rawO = T0.Load(int3(id.xy, 0)).rgb;
    float3 rawN = T1.Load(int3(id.xy, 0)).rgb;
    uint centerIdx = (local.y + 1) * 10 + (local.x + 1);
    float3 o = useBands ? DetailTileO[centerIdx] : (isHdr ? decodeProxyNormalized(rawO) : decode(rawO));
    float3 n = useBands ? DetailTileN[centerIdx] : (isHdr ? decodeProxyNormalized(rawN) : decode(rawN));
    if (isHdr && (strength == 0 || all(rawN == rawO))) {
        U0[id.xy] = float4(0, 0, 0, 1);
        U1[id.xy] = float4(0, 1, 1, 1);
        return;
    }
    float3 d = all(isfinite(o)) && all(isfinite(n)) ? n - o : 0;
    if (useBands) {
        float3 low = 0;
        float mass = 0;
        float3 guidedO = detailGuide(o, isHdr);
        [unroll] for (int y = -1; y <= 1; ++y) [unroll] for (int x = -1; x <= 1; ++x) {
            uint tileIdx = uint(int(local.y) + 1 + y) * 10 + uint(int(local.x) + 1 + x);
            float3 g = DetailTileO[tileIdx];
            float3 result = DetailTileN[tileIdx];
            if (!all(isfinite(g)) || !all(isfinite(result))) continue;
            float3 difference = detailGuide(g, isHdr) - guidedO;
            float spatial = (x == 0 ? 2 : 1) * (y == 0 ? 2 : 1);
            float w = spatial * exp(-dot(difference, difference) / .005);
            low += (result - g) * w;
            mass += w;
        }
        low /= max(mass, 1e-12);
        d = low * lowGain + (d - low) * highGain;
    }
    float4 metrics;
    d = all(isfinite(o)) ? controlled(o, d, isHdr, metrics) : 0;
    if (!all(isfinite(o))) metrics = float4(0, 1, 1, 1);
    if (isHdr) {
        if ((hdr & 2u) != 0) {
            float3 deltaProxy = 0;
            bool neutralAll = !useBands && strength == 1 && neutralLabControls();
            float3 safeRawO = float3(
                isfinite(rawO.r) ? saturate(rawO.r) : 0.0,
                isfinite(rawO.g) ? saturate(rawO.g) : 0.0,
                isfinite(rawO.b) ? saturate(rawO.b) : 0.0);
            if (neutralAll) {
                float3 safeRawN = float3(
                    isfinite(rawN.r) ? saturate(rawN.r) : safeRawO.r,
                    isfinite(rawN.g) ? saturate(rawN.g) : safeRawO.g,
                    isfinite(rawN.b) ? saturate(rawN.b) : safeRawO.b);
                deltaProxy = safeRawN - safeRawO;
            } else {
                deltaProxy = encodeProxyNormalized(o + d) - safeRawO;
            }
            U0[id.xy] = float4(deltaProxy, 1);
        } else {
            float whiteScale = hdrWhiteScale > 0.0 ? hdrWhiteScale : 1.0;
            float3 deltaLinear = d * whiteScale;
            U0[id.xy] = float4(clamp(all(isfinite(deltaLinear)) ? deltaLinear : 0, -65504.0, 65504.0), 1);
        }
    } else {
        U0[id.xy] = float4(d, 1);
    }
    U1[id.xy] = metrics;
}

float2 sparse(int2 p) {
    return float2(SparseFlow.Load(int3(clamp(p, 0, int2(flowExtent) - 1), 0))) / flowDivisor;
}
[numthreads(8,8,1)]
void Dense(uint3 id : SV_DispatchThreadID) {
    if (any(id.xy >= inferenceExtent)) return;
    float2 pos = (float2(id.xy) + .5) * float2(flowColorExtent) / float2(inferenceExtent) / flowGrid - .5;
    int2 p = int2(floor(pos));
    float2 f = frac(pos);
    float2 m = lerp(lerp(sparse(p), sparse(p + int2(1, 0)), f.x),
                    lerp(sparse(p + int2(0, 1)), sparse(p + int2(1, 1)), f.x), f.y);
    U2[id.xy] = validMotion != 0 ? m * float2(inferenceExtent) / float2(flowColorExtent) : 0;
}
[numthreads(8,8,1)]
void DenseFloat(uint3 id : SV_DispatchThreadID) {
    if (any(id.xy >= inferenceExtent)) return;
    if (validMotion == 0) { U2[id.xy] = 0; return; }
    float2 scale = float2(inferenceExtent) / max(float2(flowColorExtent), float2(1, 1));
    float2 m;
    if (all(flowExtent == inferenceExtent)) {
        m = FloatFlow.Load(int3(id.xy, 0));
    } else {
        float2 uv = (float2(id.xy) + 0.5) / float2(inferenceExtent);
        if (min(scale.x, scale.y) >= 0.5) {
            m = FloatFlow.SampleLevel(linearClamp, uv, 0);
        } else {
            float2 off = 0.25 / float2(inferenceExtent);
            m = 0.25 * (
                FloatFlow.SampleLevel(linearClamp, uv + float2(-off.x, -off.y), 0) +
                FloatFlow.SampleLevel(linearClamp, uv + float2( off.x, -off.y), 0) +
                FloatFlow.SampleLevel(linearClamp, uv + float2(-off.x,  off.y), 0) +
                FloatFlow.SampleLevel(linearClamp, uv + float2( off.x,  off.y), 0));
        }
    }
    m = (m / max(flowDivisor, 1e-6)) * scale;
    U2[id.xy] = all(isfinite(m)) ? m : float2(0, 0);
}
[numthreads(8,8,1)]
void FlowColor(uint3 id : SV_DispatchThreadID) {
    if (any(id.xy >= flowColorExtent)) return;
    float4 c = T0.SampleLevel(linearClamp, (id.xy + .5) / float2(flowColorExtent), 0);
    if ((stageMode & 2u) != 0) {
        float3 s = straight(c);
        U0[id.xy] = float4(all(isfinite(s)) ? s : float3(0, 0, 0), 1);
    } else {
        U0[id.xy] = c;
    }
}
[numthreads(8,8,1)]
void FlowLuma(uint3 id : SV_DispatchThreadID) {
    if (any(id.xy >= flowColorExtent)) return;
    float3 color = T0.SampleLevel(linearClamp, (id.xy + .5) / float2(flowColorExtent), 0).rgb;
    U3[id.xy] = saturate(dot(color, float3(.2126, .7152, .0722)));
}
[numthreads(8,8,1)]
void Zero(uint3 id : SV_DispatchThreadID) {
    if (any(id.xy >= inferenceExtent)) return;
    U2[id.xy] = 0;
    U3[id.xy] = 0;
}

static const float LocalHistoryExactError = 2.0 / 255.0;
static const float LocalHistorySoftLimit = 8.0 / 255.0;
static const int2 LocalHistoryTaps[4] = {int2(2, 2), int2(5, 2), int2(2, 5), int2(5, 5)};
groupshared uint LocalHistoryRequests;
groupshared uint LocalHistoryInvalid;
groupshared uint LocalHistoryBestOffset;
groupshared uint LocalHistoryBestRefinement;
groupshared float4 LocalHistoryCurrent[4];

bool IsLocalHistoryAnchor(uint lane) {
    uint2 local = uint2(lane % 8, lane / 8);
    return all((local == 2) | (local == 5));
}
float LocalHistoryColorError(float3 a, float3 b) {
    float3 difference = abs(a - b);
    return max(difference.r, max(difference.g, difference.b));
}
float LocalHistoryTrust(float error) {
    return 1 - smoothstep(LocalHistoryExactError, LocalHistorySoftLimit, error);
}
float3 GuideRgb(float3 straightRgb) {
    if ((hdr & 1u) != 0) {
        float scale = hdrWhiteScale > 0.0 ? hdrWhiteScale : 1.0;
        return straightRgb / (scale + abs(straightRgb));
    }
    return saturate(encode(straightRgb));
}
float4 GuideFromPremul(float4 c, out bool ok) {
    ok = all(isfinite(c)) && c.a > 1e-6;
    return ok ? float4(GuideRgb(straight(c)), c.a) : float4(0, 0, 0, 0);
}
float4 GuideSample(Texture2D<float4> tex, float2 uv, out bool ok) {
    return GuideFromPremul(tex.SampleLevel(linearClamp, uv, 0), ok);
}
float4 GuideRead(Texture2D<float4> tex, float2 pos, uint2 extent, bool useLoad, bool preEncoded, out bool ok) {
    float4 s = useLoad ? tex.Load(int3(int2(pos), 0))
                       : tex.SampleLevel(linearClamp, (pos + .5) / float2(extent), 0);
    if (preEncoded) {
        ok = all(isfinite(s)) && s.a > 1e-6;
        return ok ? s : float4(0, 0, 0, 0);
    }
    return GuideFromPremul(s, ok);
}
float LocalHistoryPatchError(Texture2D<float4> history, int2 tile, uint2 extent, float2 offset, bool preEncoded) {
    float2 first = tile + LocalHistoryTaps[0] + offset;
    float2 last = tile + LocalHistoryTaps[3] + offset;
    if (any(first < 0) || any(last > float2(extent) - 1)) return 1;
    const bool useLoad = all(frac(offset) == 0);
    float error = 0;
    [unroll] for (uint tap = 0; tap < 4; ++tap) {
        float2 pos = tile + LocalHistoryTaps[tap] + offset;
        bool ok;
        float4 previous = GuideRead(history, pos, extent, useLoad, preEncoded, ok);
        if (!ok || abs(LocalHistoryCurrent[tap].a - previous.a) > .02) return 1;
        error = max(error, LocalHistoryColorError(LocalHistoryCurrent[tap].rgb, previous.rgb));
    }
    return error;
}
uint LocalHistoryScore(float error, uint distance, uint index) {
    return (uint(round(saturate(error) * 4095)) << 16) | (min(distance, 255u) << 8) | (index & 255u);
}
float LocalHistoryScoreError(uint score) {
    return float(score >> 16) / 4095.0;
}
bool FindLocalHistoryOffset(Texture2D<float4> history, int2 tile, uint2 extent, float2 scale, int radius,
                            uint lane, float4 currentGuide, bool currentOk, bool needsRecovery,
                            bool preEncoded, out float2 offset, out float patchError) {
    offset = 0;
    patchError = 1;
    if (any(tile + LocalHistoryTaps[0] < 0) || any(tile + LocalHistoryTaps[3] >= int2(extent))) return false;
    if (lane == 0) {
        LocalHistoryRequests = 0;
        LocalHistoryInvalid = 0;
        LocalHistoryBestOffset = 0xffffffff;
        LocalHistoryBestRefinement = 0xffffffff;
    }
    uint2 local = uint2(lane % 8, lane / 8);
    bool anchor = IsLocalHistoryAnchor(lane);
    if (anchor) LocalHistoryCurrent[uint(local.x == 5) + 2 * uint(local.y == 5)] = currentGuide;
    GroupMemoryBarrierWithGroupSync();
    if (anchor && !currentOk) InterlockedAdd(LocalHistoryInvalid, 1);
    if (anchor && needsRecovery) InterlockedAdd(LocalHistoryRequests, 1);
    GroupMemoryBarrierWithGroupSync();
    if (LocalHistoryInvalid > 0 || LocalHistoryRequests < 2) return false;
    float spread = max(LocalHistoryColorError(LocalHistoryCurrent[0].rgb, LocalHistoryCurrent[1].rgb),
                   max(LocalHistoryColorError(LocalHistoryCurrent[0].rgb, LocalHistoryCurrent[2].rgb),
                       LocalHistoryColorError(LocalHistoryCurrent[0].rgb, LocalHistoryCurrent[3].rgb)));
    if (!isfinite(spread) || spread < 3 * LocalHistoryExactError) return false;

    uint localBest = 0xffffffff;
    const uint side = uint(2 * radius + 1);
    [loop] for (uint candidate = lane; candidate < side * side; candidate += 64) {
        int2 delta = int2(candidate % side, candidate / side) - radius;
        float error = LocalHistoryPatchError(history, tile, extent, delta * scale, preEncoded);
        localBest = min(localBest, LocalHistoryScore(error, uint(dot(float2(delta), float2(delta))), candidate));
    }
    if (localBest != 0xffffffff) InterlockedMin(LocalHistoryBestOffset, localBest);
    GroupMemoryBarrierWithGroupSync();
    uint chosen = LocalHistoryBestOffset & 255;
    int2 coarse = int2(chosen % side, chosen / side) - radius;
    offset = coarse * scale;
    patchError = LocalHistoryScoreError(LocalHistoryBestOffset);
    if (patchError <= LocalHistoryExactError) return true;

    if (lane < 9) {
        int2 subpixel = int2(lane % 3, lane / 3) - 1;
        float2 delta = coarse + .5 * subpixel;
        if (all(abs(delta) <= radius)) {
            float error = LocalHistoryPatchError(history, tile, extent, delta * scale, preEncoded);
            uint distance = uint(round(dot(delta, delta) * 4));
            InterlockedMin(LocalHistoryBestRefinement, LocalHistoryScore(error, distance, lane));
        }
    }
    GroupMemoryBarrierWithGroupSync();
    if (LocalHistoryBestRefinement != 0xffffffff) {
        float refinedError = LocalHistoryScoreError(LocalHistoryBestRefinement);
        if (refinedError < patchError) {
            uint sub = LocalHistoryBestRefinement & 255;
            offset = (coarse + .5 * (int2(sub % 3, sub / 3) - 1)) * scale;
            patchError = refinedError;
        }
    }
    return patchError < LocalHistorySoftLimit;
}
bool StationaryGuideMatchReuse(int2 pixel) {
    [unroll] for (int y = -1; y <= 1; ++y) {
        [unroll] for (int x = -1; x <= 1; ++x) {
            int2 q = clamp(pixel + int2(x, y), 0, int2(inferenceExtent) - 1);
            float2 quv = (q + .5) / float2(inferenceExtent);
            bool cOk, rOk;
            float4 cg = GuideSample(T0, quv, cOk);
            float4 rg = GuideSample(T2, quv, rOk);
            if (!cOk || !rOk || abs(cg.a - rg.a) > .02 ||
                LocalHistoryColorError(cg.rgb, rg.rgb) > LocalHistoryExactError) return false;
        }
    }
    return true;
}
// Reuse reads an immutable full-NR residual and its actual source reference.
// T3..T5 contain successive backward motions, newest first, in inference pixels.
// Alpha is validity, not opacity; the source/reference FP16 textures retain alpha.
[numthreads(8,8,1)]
void Reuse(uint3 id : SV_DispatchThreadID, uint3 group : SV_GroupID, uint lane : SV_GroupIndex) {
    bool active = all(id.xy < inferenceExtent);
    float2 uv = active ? (id.xy + .5) / float2(inferenceExtent) : 0;
    float2 referenceUv = uv;
    float confidence = active && residualAge >= 1 && residualAge <= 3 && residualReuse != 0 ? 1 : 0;
    float2 border = .5 / float2(inferenceExtent);
    if (active && residualReuse == 2) {
        if (validMotion == 0) confidence = 0;
        [unroll] for (uint i = 0; i < 3; ++i) {
            if (i >= residualAge || confidence == 0) break;
            float2 mv = i == 0 ? T3.SampleLevel(linearClamp, referenceUv, 0).xy :
                        i == 1 ? T4.SampleLevel(linearClamp, referenceUv, 0).xy :
                                 T5.SampleLevel(linearClamp, referenceUv, 0).xy;
            if (!all(isfinite(mv))) { confidence = 0; break; }
            referenceUv += mv / float2(inferenceExtent);
            if (any(referenceUv < border) || any(referenceUv > 1 - border)) confidence = 0;
        }
    }
    float4 current = active ? T0.SampleLevel(linearClamp, uv, 0) : 0;
    float4 reference = active ? T2.SampleLevel(linearClamp, referenceUv, 0) : 0;
    float4 residual = active ? T1.SampleLevel(linearClamp, referenceUv, 0) : 0;
    if (!active || !all(isfinite(current)) || !all(isfinite(reference)) || !all(isfinite(residual)) ||
        current.a <= 1e-6 || reference.a <= 1e-6) confidence = 0;
    if (active) {
        float3 curCmp = (hdr & 1u) != 0 ? GuideRgb(straight(current)) : straight(current);
        float3 refCmp = (hdr & 1u) != 0 ? GuideRgb(straight(reference)) : straight(reference);
        float difference = length(curCmp - refCmp);
        confidence *= (1 - smoothstep(.015, .12, difference)) *
                      (1 - smoothstep(.02, .15, abs(current.a - reference.a))) * saturate(residual.a);
    }
    bool allowRecovery = (recoveryFlags & 1u) != 0 && residualReuse == 2 &&
        residualAge >= 1 && residualAge <= 3 && validMotion != 0;
    if (allowRecovery) {
        bool curOk = false;
        float4 curGuide = active ? GuideFromPremul(current, curOk) : 0;
        bool needsPatch = active && curOk && confidence < .75;
        if (needsPatch && StationaryGuideMatchReuse(int2(id.xy))) {
            float4 sameResidual = T1.SampleLevel(linearClamp, uv, 0);
            if (all(isfinite(sameResidual)) && saturate(sameResidual.a) > confidence) {
                residual = sameResidual;
                confidence = saturate(sameResidual.a);
            }
        }
        bool rejected = active && curOk && confidence < 1.0;
        float2 offset;
        float patchError;
        bool found = FindLocalHistoryOffset(T2, int2(group.xy * 8), inferenceExtent,
            float2(inferenceExtent) / float2(sourceExtent), int(min(6u, 3u * residualAge)),
            lane, curGuide, curOk, needsPatch, false, offset, patchError);
        if (found && rejected) {
            float2 previous = float2(id.xy) + offset;
            if (all(previous >= 0) && all(previous <= float2(inferenceExtent) - 1)) {
                float2 candUv = (previous + .5) / float2(inferenceExtent);
                bool refOk;
                float4 refGuide = GuideSample(T2, candUv, refOk);
                float4 candResidual = T1.SampleLevel(linearClamp, candUv, 0);
                if (refOk && all(isfinite(candResidual))) {
                    float pixelError = LocalHistoryColorError(curGuide.rgb, refGuide.rgb);
                    float alphaTrust = 1 - smoothstep(.02, .15, abs(curGuide.a - refGuide.a));
                    float recovered = LocalHistoryTrust(max(patchError, pixelError)) * alphaTrust * saturate(candResidual.a);
                    if (recovered > confidence) {
                        residual = candResidual;
                        confidence = recovered;
                    }
                }
            }
        }
    }
    if (!active) return;
    U0[id.xy] = float4(confidence > 0 ? residual.rgb * confidence : 0, confidence);
}

float CatmullRom(float x) {
    x = abs(x);
    if (x < 1.0) return ((1.5 * x - 2.5) * x) * x + 1.0;
    if (x < 2.0) return ((-0.5 * x + 2.5) * x - 4.0) * x + 2.0;
    return 0.0;
}
float4 sampleDeltaProxyCatmullRom(Texture2D<float4> tex, int2 pixel) {
    float2 pos = (float2(pixel) + 0.5) * float2(inferenceExtent) / float2(sourceExtent) - 0.5;
    int2 center = int2(floor(pos));
    float wx[4], wy[4];
    float sumWx = 0.0, sumWy = 0.0;
    [unroll] for (int k = 0; k < 4; ++k) {
        wx[k] = CatmullRom(pos.x - float(center.x + k - 1));
        wy[k] = CatmullRom(pos.y - float(center.y + k - 1));
        sumWx += wx[k];
        sumWy += wy[k];
    }
    float invWx = abs(sumWx) > 1e-6 ? rcp(sumWx) : 1.0;
    float invWy = abs(sumWy) > 1e-6 ? rcp(sumWy) : 1.0;
    float3 resY = 0.0;
    float3 minY = 65504.0;
    float3 maxY = -65504.0;
    bool allValid = true;
    [unroll] for (int j = 0; j < 4; ++j) {
        int sy = clamp(center.y + j - 1, 0, int(inferenceExtent.y) - 1);
        float3 resX = 0.0;
        float3 minX = 65504.0;
        float3 maxX = -65504.0;
        [unroll] for (int i = 0; i < 4; ++i) {
            int sx = clamp(center.x + i - 1, 0, int(inferenceExtent.x) - 1);
            float4 s = tex.Load(int3(sx, sy, 0));
            if (!all(isfinite(s))) { allValid = false; s = 0; }
            minX = min(minX, s.rgb);
            maxX = max(maxX, s.rgb);
            resX += s.rgb * wx[i];
        }
        float3 row = clamp(resX * invWx, minX, maxX);
        minY = min(minY, row);
        maxY = max(maxY, row);
        resY += row * wy[j];
    }
    float3 result = clamp(resY * invWy, minY, maxY);
    float validity = allValid ? saturate(tex.SampleLevel(linearClamp, (float2(pixel) + 0.5) / float2(sourceExtent), 0).a) : 0.0;
    return float4(result, validity);
}
float4 rawDeltaAt(Texture2D<float4> tex, int2 pixel) {
    float4 result;
    if (all(sourceExtent == inferenceExtent)) result = tex.Load(int3(pixel, 0));
    else if ((hdr & 2u) != 0) result = sampleDeltaProxyCatmullRom(tex, pixel);
    else result = tex.SampleLevel(linearClamp, (float2(pixel) + .5) / float2(sourceExtent), 0);
    return result;
}

groupshared float4 TempTileGuide[100];
groupshared float4 TempTileRes[100];
groupshared float2 TempTileMotion[100];

void LoadTemporalTileSample(uint idx, int2 tileOrigin, bool useMotion) {
    uint ty = idx / 10;
    uint tx = idx % 10;
    int2 q = clamp(tileOrigin + int2(tx, ty), int2(0, 0), int2(sourceExtent) - 1);
    bool ok;
    float4 g = GuideFromPremul(T2.Load(int3(q, 0)), ok);
    TempTileGuide[idx] = ok ? g : float4(0, 0, 0, -1);
    float4 obs = rawDeltaAt(T0, q);
    bool obsOk = all(isfinite(obs.rgb)) && isfinite(obs.a);
    TempTileRes[idx] = obsOk ? float4(obs.rgb, saturate(obs.a)) : float4(0, 0, 0, -1);
    if (useMotion) {
        TempTileMotion[idx] = T4.SampleLevel(linearClamp, (q + .5) / float2(sourceExtent), 0).xy
            * float2(sourceExtent) / float2(inferenceExtent);
    }
}
bool InsideSource(int2 p) { return all(p >= 0) && all(p < int2(sourceExtent)); }
bool TemporalPreviousPosTile(int2 p, uint tileIdx, bool localMatch, float2 offset, out float2 previousPos, out float2 mv) {
    mv = 0;
    if (!InsideSource(p)) { previousPos = 0; return false; }
    if (localMatch) {
        previousPos = float2(p) + offset;
    } else {
        if (afMode >= 2 && validMotion != 0) mv = TempTileMotion[tileIdx];
        if (!all(isfinite(mv))) { previousPos = 0; return false; }
        previousPos = float2(p) + mv;
    }
    return all(previousPos >= 0) && all(previousPos <= float2(sourceExtent) - 1);
}
struct TemporalPatch {
    float2 previousPos;
    float2 previousUv;
    float3 lo, hi;
    float confidence;
};
TemporalPatch MatchTemporalPatch(int2 p, uint2 local, float3 current, bool localMatch, float2 offset, float errorLimit, bool preEncoded) {
    TemporalPatch patch;
    patch.previousPos = float2(p);
    patch.previousUv = (p + .5) / float2(sourceExtent);
    patch.lo = patch.hi = current;
    patch.confidence = 0;
    uint centerIdx = (local.y + 1) * 10 + (local.x + 1);
    float2 centerPrev, centerMv;
    if (!TemporalPreviousPosTile(p, centerIdx, localMatch, offset, centerPrev, centerMv)) return patch;
    patch.previousPos = centerPrev;
    patch.previousUv = (centerPrev + .5) / float2(sourceExtent);
    const bool useLoad = (afMode < 2 || validMotion == 0) && (!localMatch || all(frac(offset) == 0));

    // Center-pixel early-out before reading 8 neighbors.
    float4 curGuide0 = TempTileGuide[centerIdx];
    float4 res0 = TempTileRes[centerIdx];
    bool oldOk0;
    float4 oldGuide0 = GuideRead(T3, centerPrev, sourceExtent, useLoad, preEncoded, oldOk0);
    if (curGuide0.a <= 0 || !oldOk0 || res0.a < 0) return patch;
    float e0 = LocalHistoryColorError(curGuide0.rgb, oldGuide0.rgb);
    float a0 = abs(curGuide0.a - oldGuide0.a);
    if (e0 > errorLimit || e0 >= .10 || a0 >= .15) return patch;

    float error = e0 / 9.0, maximumError = e0, maxAlphaDiff = a0;
    patch.lo = min(patch.lo, res0.rgb);
    patch.hi = max(patch.hi, res0.rgb);
    bool valid = true;
    [loop] for (int y = -1; y <= 1; ++y) {
        [unroll] for (int x = -1; x <= 1; ++x) {
            if (x == 0 && y == 0) continue;
            int2 n = p + int2(x, y);
            uint tileIdx = uint(int(local.y) + 1 + y) * 10 + uint(int(local.x) + 1 + x);
            float2 prevN, mvN;
            if (!TemporalPreviousPosTile(n, tileIdx, localMatch, offset, prevN, mvN)) { valid = false; continue; }
            if (!localMatch && afMode >= 2 && validMotion != 0 && any(abs(mvN - centerMv) > 2)) {
                valid = false; continue;
            }
            float4 curGuide = TempTileGuide[tileIdx];
            float4 resN = TempTileRes[tileIdx];
            bool oldOk;
            float4 oldGuide = GuideRead(T3, prevN, sourceExtent, useLoad, preEncoded, oldOk);
            if (curGuide.a <= 0 || !oldOk || resN.a < 0) { valid = false; continue; }
            float e = LocalHistoryColorError(curGuide.rgb, oldGuide.rgb);
            error += e / 9.0;
            maximumError = max(maximumError, e);
            maxAlphaDiff = max(maxAlphaDiff, abs(curGuide.a - oldGuide.a));
            patch.lo = min(patch.lo, resN.rgb);
            patch.hi = max(patch.hi, resN.rgb);
        }
    }
    if (valid && maximumError <= errorLimit)
        patch.confidence = (1 - smoothstep(.008, .04, error)) *
                           (1 - smoothstep(.025, .10, maximumError)) *
                           (1 - smoothstep(.02, .15, maxAlphaDiff));
    return patch;
}
[numthreads(8,8,1)]
void Temporal(uint3 id : SV_DispatchThreadID, uint3 group : SV_GroupID, uint lane : SV_GroupIndex) {
    const bool active = all(id.xy < sourceExtent);
    const bool preEncoded = (stageMode & 1u) != 0;
    const bool useHistory = validHistory != 0 && afMode != 0 && debugView == 0 && view == 0;
    const bool useMotion = afMode >= 2 && validMotion != 0;
    if (useHistory) {
        int2 tileOrigin = int2(group.xy * 8) - 1;
        LoadTemporalTileSample(lane, tileOrigin, useMotion);
        if (lane < 36) LoadTemporalTileSample(lane + 64, tileOrigin, useMotion);
        GroupMemoryBarrierWithGroupSync();
    }
    const uint2 local = uint2(lane % 8, lane / 8);
    const uint centerIdx = (local.y + 1) * 10 + (local.x + 1);
    const bool allowRecovery = (recoveryFlags & 1u) != 0 && useHistory && useMotion;
    float2 recoveredOffset = 0;
    float recoveredPatchError = 1;
    bool recoveredFound = false;
    if (allowRecovery) {
        float4 curGuide = active ? TempTileGuide[centerIdx] : 0;
        bool curOk = active && curGuide.a > 0;
        bool needsRecovery = false;
        if (curOk) {
            float2 prevPos, mv;
            needsRecovery = !TemporalPreviousPosTile(int2(id.xy), centerIdx, false, 0, prevPos, mv);
            if (!needsRecovery) {
                bool oldOk;
                float4 oldGuide = GuideRead(T3, prevPos, sourceExtent, false, preEncoded, oldOk);
                needsRecovery = !oldOk || abs(curGuide.a - oldGuide.a) > .02 ||
                    LocalHistoryColorError(curGuide.rgb, oldGuide.rgb) > .02;
            }
        }
        recoveredFound = FindLocalHistoryOffset(T3, int2(group.xy * 8), sourceExtent, float2(1, 1), 3,
            lane, curGuide, curOk, needsRecovery, preEncoded, recoveredOffset, recoveredPatchError);
    }
    if (!active) return;
    if (preEncoded) {
        float4 g;
        bool ok;
        if (useHistory) { g = TempTileGuide[centerIdx]; ok = g.a > 0; }
        else g = GuideFromPremul(T2.Load(int3(id.xy, 0)), ok);
        U1[id.xy] = ok ? g : float4(0, 0, 0, 0);
    }
    float4 observation = useHistory ? TempTileRes[centerIdx] : rawDeltaAt(T0, int2(id.xy));
    if (useHistory && observation.a < 0) { U0[id.xy] = 0; return; }
    float3 current = observation.rgb;
    if (!all(isfinite(current)) || !isfinite(observation.a)) {
        U0[id.xy] = 0; return;
    }
    float validity = saturate(observation.a);
    if (validity == 0) {
        U0[id.xy] = 0; return;
    }
    float3 stable = current;
    // Diagnostics inspect this observation without adding temporal history.
    if (useHistory && any(current != 0)) {
        TemporalPatch patch = MatchTemporalPatch(int2(id.xy), local, current, false, 0, 1.0, preEncoded);
        bool usedLocal = false;
        float2 usedOffset = 0;
        if (allowRecovery) {
            if (recoveredFound && patch.confidence < .5) {
                TemporalPatch recovered = MatchTemporalPatch(int2(id.xy), local, current, true, recoveredOffset, LocalHistorySoftLimit, preEncoded);
                recovered.confidence *= LocalHistoryTrust(recoveredPatchError);
                if (recovered.confidence > patch.confidence) { patch = recovered; usedLocal = true; usedOffset = recoveredOffset; }
            }
            if (patch.confidence < .5) {
                TemporalPatch stationary = MatchTemporalPatch(int2(id.xy), local, current, true, 0, LocalHistoryExactError, preEncoded);
                if (stationary.confidence > patch.confidence) { patch = stationary; usedLocal = true; usedOffset = 0; }
            }
        }
        float2 referenceUv = patch.previousUv;
        float confidence = patch.confidence;
        const bool useLoad = !useMotion && (!usedLocal || all(frac(usedOffset) == 0));
        float4 historySample = useLoad
            ? T1.Load(int3(int2(patch.previousPos), 0))
            : T1.SampleLevel(linearClamp, referenceUv, 0);
        confidence *= validity * saturate(historySample.a);
        float3 history = historySample.rgb;
        float clampMargin = ((hdr & 1u) != 0 && (hdr & 2u) == 0) ? .015 * max(hdrWhiteScale, 1.0) : .015;
        history = clamp(history, patch.lo - clampMargin, patch.hi + clampMargin);
        float weight = afWeight;
        if (afMode == 3) {
            // Appearing correction builds slowly, disappearing correction releases fast.
            float scale = ((hdr & 1u) != 0 && (hdr & 2u) == 0) ? max(hdrWhiteScale, 1.0) : 1.0;
            weight = length(current) > length(history) ? appearWeight : min(afWeight, .45);
            weight *= 1 - smoothstep(.015 * scale, .10 * scale, length(current - history));
        }
        if (afMode == 4) {
            float3 low = 0;
            [unroll] for (int y = -1; y <= 1; ++y) [unroll] for (int x = -1; x <= 1; ++x) {
                uint tileIdx = uint(int(local.y) + 1 + y) * 10 + uint(int(local.x) + 1 + x);
                float4 tr = TempTileRes[tileIdx];
                low += (tr.a >= 0 ? tr.rgb : float3(0, 0, 0)) / 9.0;
            }
            float3 oldLow = 0;
            [unroll] for (int oy = -1; oy <= 1; ++oy) [unroll] for (int ox = -1; ox <= 1; ++ox) {
                if (useLoad) {
                    int2 q = clamp(int2(patch.previousPos) + int2(ox, oy), 0, int2(sourceExtent) - 1);
                    oldLow += T1.Load(int3(q, 0)).rgb / 9.0;
                } else {
                    oldLow += T1.SampleLevel(linearClamp, referenceUv + float2(ox, oy) / float2(sourceExtent), 0).rgb / 9.0;
                }
            }
            stable = current - low + lerp(low, clamp(oldLow, low - clampMargin, low + clampMargin), weight * confidence);
        } else {
            stable = lerp(current, history, weight * confidence);
        }
    }
    // A disappearing component clears its old enhancement immediately, even
    // in the low-frequency AF mode. Rejected reuse cannot resurrect history.
    stable = float3(current.r == 0 ? 0 : stable.r, current.g == 0 ? 0 : stable.g,
                    current.b == 0 ? 0 : stable.b);
    U0[id.xy] = float4(all(isfinite(stable)) ? stable : 0, validity);
}

bool inGamut(float3 color) { return all(color >= -1e-6) && all(color <= 1.000001); }
// The single SDR output boundary, after residual upsampling, AF and output mixing.
// In-gamut values keep their exact RGB; out-of-gamut colors follow a constant
// Oklab lightness/hue ray (12 iterations = 2^-12 < 0.00025).
float3 finalizeColor(float3 color, out float scale) {
    scale = 1;
    if (all(color >= 0) && all(color <= 1)) return color;
    float3 lab = toLab(color);
    lab.x = saturate(lab.x);
    float3 rgb = fromLab(lab);
    if (!inGamut(rgb)) {
        float lo = 0, hi = 1;
        [loop] for (int i = 0; i < 12; ++i) {
            float mid = (lo + hi) * .5;
            if (inGamut(fromLab(float3(lab.x, lab.yz * mid)))) lo = mid; else hi = mid;
        }
        scale = lo;
        rgb = fromLab(float3(lab.x, lab.yz * lo));
    }
    return saturate(rgb);
}
[numthreads(8,8,1)]
void Compose(uint3 id : SV_DispatchThreadID) {
    if (any(id.xy >= sourceExtent)) return;
    const bool isHdr = (hdr & 1u) != 0;
    const bool hdrProxyDelta = (hdr & 2u) != 0;
    float2 uv = (id.xy + .5) / float2(sourceExtent);
    float4 original = T0.Load(int3(id.xy, 0));
    float4 observation;
    if (afMode != 0 || all(sourceExtent == inferenceExtent)) {
        observation = T1.Load(int3(id.xy, 0));
    } else if (hdrProxyDelta) {
        observation = sampleDeltaProxyCatmullRom(T1, int2(id.xy));
    } else {
        observation = T1.SampleLevel(linearClamp, uv, 0);
    }
    float3 delta = observation.rgb;
    float validity = isfinite(observation.a) ? saturate(observation.a) : 0.0;
    // Direct composition may read the inference residual when AF is disabled.
    // Preserve Temporal's observation guard, including diagnostic/alpha paths.
    if (!all(isfinite(delta)) || validity == 0) delta = 0;
    delta = float3(delta.r == 0 ? 0 : delta.r, delta.g == 0 ? 0 : delta.g,
                   delta.b == 0 ? 0 : delta.b);
    if (view == 1 || (view == 2 && uv.x < .5)) { U0[id.xy] = original; return; }
    // Preserve the real premultiplied original, including FP16 quantization.
    if (debugView == 0 && view != 3 && (mix == 0 || all(delta == 0))) {
        U0[id.xy] = original; return;
    }
    if (original.a <= 1e-6) { U0[id.xy] = float4(0, 0, 0, original.a); return; }
    float3 origStraight = straight(original);
    if (isHdr && hdrProxyDelta && any(delta != 0)) {
        float3 baseProxy = encodeHdrProxy(origStraight);
        float3 targetProxy = saturate(baseProxy + delta);
        delta = decodeHdrProxy(targetProxy) - decodeHdrProxy(baseProxy);
    }
    float3 color = origStraight + delta * mix;
    if (!all(isfinite(color))) { U0[id.xy] = original; return; }
    float gamutScale = 1.0;
    if (!isHdr) {
        color = finalizeColor(color, gamutScale);
    } else {
        float peakLinear = max(hdrPeakScale, 1.0) * (hdrWhiteScale > 0.0 ? hdrWhiteScale : 1.0);
        bool inRange = all(isfinite(color)) && all(color >= 0.0) && all(color <= peakLinear);
        gamutScale = inRange ? 1.0 : 0.5;
        color = clamp(color, -65504.0, 65504.0);
    }
    if (debugView != 0 || view == 3) {
        float whiteScale = isHdr && hdrWhiteScale > 0.0 ? hdrWhiteScale : 1.0;
        if (debugView != 0) {
            float4 m = T2.SampleLevel(linearClamp, uv, 0);
            float3 normDelta = isHdr ? delta / max(whiteScale, 1.0) : delta;
            if (debugView == 1) color = abs(normDelta) * 8;
            else if (debugView == 2) color = max(normDelta, 0) * 8;
            else if (debugView == 3) color = max(-normDelta, 0) * 8;
            else if (debugView == 4) color = m.y;
            else if (debugView == 5) color = m.z;
            else if (debugView == 6) color = gamutScale;
            else {
                float invS = isHdr ? (invHdrWhiteScale > 0.0 ? invHdrWhiteScale : 1.0) : 1.0;
                color = abs(toLab(color * invS) - toLab(origStraight * invS)) * 8;
            }
        }
        if (view == 3) color = .18 + (isHdr ? delta / max(whiteScale, 1.0) : delta) * 8;
        if (!all(isfinite(color))) { U0[id.xy] = original; return; }
        if (!isHdr) {
            float ignored;
            color = finalizeColor(color, ignored);
        } else {
            color = saturate(color) * whiteScale;
        }
    }
    U0[id.xy] = float4(color * original.a, original.a);
}
#endif
