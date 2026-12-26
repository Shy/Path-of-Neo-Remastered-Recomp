// LOCAL (PON): the storm (agent/rain, research\log_rain.md): the remastered weather of the rain levels, all procedural.
//   storm_surface  one full screen pass over the finished scene: wet ground with screen space reflections and drop
//                  ripples, a wet sheen on walls and characters, far rain sheets, drifting mist, storm sky, lightning.
//   drop_vs/ps     rain streaks: instanced quads in a box around the camera, in the level's own space, motion stretched,
//                  hidden by the scene depth.
//   splash_vs/ps   splashes: each finds the ground under its own spot by marching the depth, so it stays on the geometry.
// The camera is the level geometry's own world-view-projection (render_thread.cpp StormCamera), so all of it holds still
// in the world while the camera moves, at any aspect ratio.
#pragma once

namespace gpu {

// the constants, one block for the shaders (StormCb in d3d12.cpp has the same order)
inline constexpr const char* kStormHlsl = R"(
cbuffer P : register(b0) {
    float4 mx, my, mw;      // world -> (x, y, w): guest pixel = vp.xy * (x, y) / w + vp.zw, w = view depth
    float4 ix, iy, iz;      // inverse of the 3x3 of mx, my, mw
    float4 vp;              // c-96.xy, c-95.xy
    float4 zp;              // zx, zy, c-96.w, debug
    float4 scr;             // guest w, h, host w, h
    float4 cam;             // camera position, time (s)
    float4 upv;             // world up, world units per metre
    float4 rgt;             // a horizontal world axis, focal length in host pixels
    float4 fwd;             // the other horizontal world axis
    float4 cvel;            // camera velocity (units/s), streak exposure (s)
    float4 amt;             // rain, wet, mist, flash
    float4 bolt;            // lightning: horizontal direction (on rgt, fwd), seed, bolt strength
    float4 kind;            // x: 1 = snow instead of rain; y: 1 = the crater (more water, thicker air)
};
Texture2D img : register(t0);          // the scene before the storm
Texture2D<float> zb : register(t1);    // the w buffer
SamplerState ls : register(s0);

float hashu(uint x) { x ^= x >> 16; x *= 0x7feb352d; x ^= x >> 15; x *= 0x846ca68b; x ^= x >> 16; return x * (1.0 / 4294967296.0); }
float hash11(float n) { return hashu(uint(int(n)) * 2654435761u + 1013u); }
float hash2(float2 p) { return hashu(uint(int(p.x)) * 73856093u ^ uint(int(p.y)) * 19349663u); }
float vnoise(float2 p) {
    float2 i = floor(p), f = p - i;
    f = f * f * (3 - 2 * f);
    return lerp(lerp(hash2(i), hash2(i + float2(1, 0)), f.x), lerp(hash2(i + float2(0, 1)), hash2(i + 1), f.x), f.y);
}
float fbm(float2 p) { return vnoise(p) * 0.55 + vnoise(p * 2.13 + 17.3) * 0.30 + vnoise(p * 4.41 + 5.1) * 0.15; }
float3 lumw() { return float3(0.299, 0.587, 0.114); }

// view depth of the scene at uv, 0 = nothing drawn (sky, or a letterbox bar)
float sdepth(float2 uv) {
    if (any(uv < 0) || any(uv >= 1)) return 0;
    float2 sz;
    zb.GetDimensions(sz.x, sz.y);
    float d = zb.Load(int3(uv * sz, 0));
    return d > 1e-7 ? zp.x * zp.y / (d + zp.x) / zp.z : 0;
}
float3 project(float3 p) {  // uv, view depth
    float4 h = float4(p, 1);
    float w = dot(mw, h);
    float2 g = float2(dot(mx, h), dot(my, h)) / w * vp.xy + vp.zw;
    return float3(g / scr.xy, w);
}
// LOCAL (PON): the way from the camera to the pixel at view depth w, never going through the level's own coordinates. 17:4
// stands at 50,000 units: "a point 1 unit ahead minus the camera" left so few float bits that the direction came in steps
// several pixels wide, and the far rain drew as hard grey squares. Take differences and directions from this, not from unproject.
float3 view_ray(float2 uv, float w) {
    float2 X = (uv * scr.xy - vp.zw) / vp.xy;
    float3 v = float3(X * w, w);
    return float3(dot(ix.xyz, v), dot(iy.xyz, v), dot(iz.xyz, v));
}
float3 unproject(float2 uv, float w) { return cam.xyz + view_ray(uv, w); }
// the normal from the depth, taking on each axis the neighbour nearer in depth (edges stay sharp)
float3 snormal(float2 uv, float w, out float flatness) {
    float3 p = view_ray(uv, w);  // LOCAL (PON): camera relative (see view_ray)
    float2 t = 2.0 / scr.zw;
    float wl = sdepth(uv - float2(t.x, 0)), wr = sdepth(uv + float2(t.x, 0));
    float wu = sdepth(uv - float2(0, t.y)), wd = sdepth(uv + float2(0, t.y));
    bool r = wr > 0 && (wl <= 0 || abs(wr - w) < abs(wl - w));
    bool d = wd > 0 && (wu <= 0 || abs(wd - w) < abs(wu - w));
    float3 a = r ? view_ray(uv + float2(t.x, 0), wr) - p : p - view_ray(uv - float2(t.x, 0), wl);
    float3 b = d ? view_ray(uv + float2(0, t.y), wd) - p : p - view_ray(uv - float2(0, t.y), wu);
    float3 n = normalize(cross(a, b));
    if (dot(n, p) > 0) n = -n;
    flatness = saturate(1 - (abs(wl + wr - 2 * w) + abs(wu + wd - 2 * w)) / (0.02 * w));
    return n;
}
// the light standing around a place of the picture: a wide soft average (the rain and the mist take its colour)
float3 ambient(float2 uv, float r) {
    float3 s = 0;
    float2 a = float2(r * scr.w / scr.z, r);
    [unroll] for (int k = 0; k < 8; k++) {
        float an = k * 0.785398 + 0.3;
        float2 o = float2(cos(an), sin(an)) * a * ((k & 1) ? 1.0 : 0.45);
        s += img.SampleLevel(ls, saturate(uv + o), 0).rgb;
    }
    return s / 8;
}

// ---------------------------------------------------------------- surfaces, sheets, mist, sky
struct O { float4 p : SV_Position; float2 uv : TEXCOORD0; };
O vs(uint id : SV_VertexID) {
    O o;
    o.uv = float2((id << 1) & 2, id & 2);
    o.p = float4(o.uv * float2(2, -2) + float2(-1, 1), 0, 1);
    return o;
}

// drop ripples on the ground: the slope (xy) and the ring's light (z) at a ground point in metres
float3 ripples(float2 g, float t) {
    float3 sum = 0;
    [unroll] for (int layer = 0; layer < 2; layer++) {
        float2x2 turn = layer ? float2x2(0.80, -0.60, 0.60, 0.80) : float2x2(1, 0, 0, 1);
        float2 q = mul(turn, g) / (layer ? 0.53 : 0.29) + layer * 37.7;
        float2 sl = 0;
        float2 cell = floor(q);
        [unroll] for (int j = -1; j <= 1; j++)
        [unroll] for (int i = -1; i <= 1; i++) {
            float2 c = cell + float2(i, j);
            float h = hash2(c + layer * 101);
            float ph = t * (1.25 + h * 0.6) + h * 13;
            float age = frac(ph);
            float2 centre = c + float2(hash2(c * 3 + floor(ph)), hash2(c * 7 - floor(ph)));
            float2 d = q - centre;
            float r = length(d), rad = 0.04 + age * (0.30 + 0.62 * frac(h * 13.7));
            float x = (r - rad) * (8 + 9 * frac(h * 5.3));
            float env = exp(-x * x) * (1 - age) * (1 - age) * step(0.30, frac(h * 7.3 + floor(ph) * 0.618));
            env *= 0.35 + 1.0 * frac(h * 3.1 + floor(ph) * 0.37);
            sl += d / max(r, 1e-3) * (-x * env);
            sum.z += env;
        }
        sum.xy += mul(sl, turn);
    }
    return sum * (0.25 + 1.5 * smoothstep(0.25, 0.75, vnoise(g * 0.55 + float2(t * 0.35, -t * 0.2))));
}

// rain seen far away: falling dashes on a cylinder of radius R metres around the camera
float sheet(float3 dir, float R, float t, float seed) {
    float up = dot(dir, upv.xyz);
    float2 h = float2(dot(dir, rgt.xyz), dot(dir, fwd.xyz));
    float hl = length(h);
    if (hl < 0.25) return 0;
    float az = atan2(h.y, h.x) * R + seed;
    float y = dot(cam.xyz, upv.xyz) / upv.w + up / hl * R;
    float wide = 0.13;
    float col = floor(az / wide);
    float hc = hash11(col + seed * 3);
    float v = (y + t * (9 + hc * 3) + hc * 40 + az * 0.14) / (2.0 + hc);
    float dash = frac(v);
    float fx = frac(az / wide) - 0.5;
    float on = step(0.60, hash2(float2(col, floor(v))));
    float px = R / rgt.w;  // metres a pixel covers there: the dash never gets thinner than that
    float wid = max(0.014, px * 1.2);
    float curtain = 0.25 + 1.5 * smoothstep(0.2, 0.8, vnoise(float2(az * 3.0 / R + t * 0.45, y * 0.08 + t * 0.3)));
    return curtain * on * saturate(1 - abs(fx) * wide / wid) * (0.014 / wid) * smoothstep(0, 0.25, dash) * smoothstep(1, 0.45, dash);
}

float flakes(float3 dir, float R, float t, float seed) {
    float2 h = float2(dot(dir, rgt.xyz), dot(dir, fwd.xyz));
    float hl = length(h);
    if (hl < 0.25) return 0;
    float cell = R * 0.022;
    float2 q = float2(atan2(h.y, h.x) * R + seed, dot(cam.xyz, upv.xyz) / upv.w + dot(dir, upv.xyz) / hl * R);
    q.y += t * 1.1 + sin(q.x * 0.6 + t * 0.7) * 0.25;
    q.x += t * 0.35;
    float2 c = floor(q / cell);
    float2 j = float2(hash2(c), hash2(c + 57)) * 0.6 + 0.2;
    float r = length(q / cell - c - j);
    return step(0.45, hash2(c + 113)) * smoothstep(0.17, 0.05, r);
}

// snow: cold light, white lying on what faces up, thick drifting haze and far flakes
float4 snow_surface(float4 c, float2 uv, float w) {
    float t = cam.w, unit = upv.w;
    float3 dir = normalize(view_ray(uv, 1.0));
    float dist = w > 0 ? w / unit : 4000;
    float3 rgb = c.rgb;
    float3 amb = ambient(uv, 0.16);
    float amb_l = dot(amb, lumw());
    float3 cold = float3(0.80, 0.87, 1.0);
    if (w > 0 && dist < 400) {
        float3 p = unproject(uv, w);
        float flatness;
        float3 n = snormal(uv, w, flatness);
        float2 g = float2(dot(p, rgt.xyz), dot(p, fwd.xyz)) / unit;
        float lie = smoothstep(0.60, 0.95, dot(n, upv.xyz)) * smoothstep(0.30, 0.62, fbm(g * 0.9) * 0.7 + fbm(g * 4.0) * 0.3);
        float l = dot(rgb, lumw());
        float3 white = cold * saturate(0.30 + l * 0.85 + amb_l * 0.25);
        rgb = lerp(rgb, white, lie * 0.72 * amt.y);
    }
    float l2 = dot(rgb, lumw());
    rgb = lerp(rgb, l2.xxx * float3(0.93, 1.0, 1.14), 0.28 * amt.y);
    float fog = (1 - exp(-max(dist - 5, 0) * 0.016)) * (0.6 + 0.8 * fbm(float2(dot(dir, rgt.xyz), dot(dir, fwd.xyz)) * 3 + t * 0.12));
    rgb = lerp(rgb, cold * (0.18 + amb_l * 0.75), saturate(fog) * (w <= 0 ? 0.3 : 0.55) * amt.z);
    float s = 0;
    if (dist > 8) s += flakes(dir, 8, t, 0) * 0.8;
    if (dist > 15) s += flakes(dir, 15, t, 71) * 0.65;
    if (dist > 28) s += flakes(dir, 28, t, 193) * 0.5;
    rgb = lerp(rgb, cold * (0.55 + amb_l * 0.45), saturate(s) * amt.x);
    return float4(saturate(rgb), c.a);
}

float4 storm_surface(O i) : SV_Target {
    float4 c = img.SampleLevel(ls, i.uv, 0);
    float t = cam.w;
    float w = sdepth(i.uv);
    float2 X = (i.uv * scr.xy - vp.zw) / vp.xy;
    if (w <= 0 && any(abs(X) > 1.001)) return c;  // a letterbox bar
    if (kind.x > 0.5) return snow_surface(c, i.uv, w);
    float3 rgb = c.rgb;
    float3 dir = normalize(view_ray(i.uv, 1.0));
    float upd = dot(dir, upv.xyz);
    float unit = upv.w;
    float dist = w > 0 ? w / unit : 4000;  // metres
    float wet = amt.y, mist = amt.z, flash = amt.w, rain = amt.x;
    float3 cool = float3(0.56, 0.68, 0.84);
    float3 amb = ambient(i.uv, 0.16);
    float amb_l = dot(amb, lumw());
    float mask = 0;
    float3 n = upv.xyz;
    bool sky = w <= 0 || dist > 600;
    if (!sky && wet > 0.001 && dist > 0.05) {
        float3 p = unproject(i.uv, w);
        float flatness;
        n = snormal(i.uv, w, flatness);
        float nu = dot(n, upv.xyz);
        float ground = smoothstep(0.66, 0.92, nu);
        mask = ground;
        float2 g = float2(dot(p, rgt.xyz), dot(p, fwd.xyz)) / unit;
        float h = dot(p, upv.xyz) / unit;
        float near_fade = saturate(1.4 - dist / rgt.w / 0.035);  // details fade before they can shimmer
        float puddle = smoothstep(0.44 - 0.14 * kind.y, 0.58 - 0.12 * kind.y, fbm(g * 0.34)) * smoothstep(0.93 - 0.12 * kind.y, 0.99 - 0.07 * kind.y, nu);
        float3 V = -dir;
        float3 rn = n;
        float3 rip = 0;
        if (ground > 0.01) {
            rip = ripples(g, t) * near_fade * rain;
            float2 wob = float2(vnoise(g * 9 + t * 1.7), vnoise(g * 9 - t * 1.3 + 31)) - 0.5;
            float2 slope = rip.xy * 0.22 + wob * lerp(0.075, 0.018, puddle) * near_fade;
            rn = normalize(n + rgt.xyz * slope.x + fwd.xyz * slope.y);
        } else {
            // water running down the walls and over shoulders
            float2 s = float2((g.x + g.y) * 14, h * 1.6 + t * 1.1);
            float run = vnoise(s) - 0.5;
            float run2 = vnoise(s * float2(2.3, 1.9) + float2(9, t * 0.9)) - 0.5;
            rn = normalize(n + (rgt.xyz * run + fwd.xyz * run2) * 0.55 * near_fade);
        }
        float ndv = saturate(dot(rn, V));
        float F = 0.03 + 0.97 * pow(1 - ndv, 5);
        float l = dot(rgb, lumw());
        // wet materials are darker and richer
        float3 base = lerp(l.xxx, rgb, 1.18) * lerp(0.93, lerp(0.78, 0.54, puddle), ground);
        float3 R = reflect(dir, rn);
        float3 refl = 0;
        float hit = 0;
        if (ground > 0.01) {
            float rn_up = dot(R, n);
            if (rn_up < 0.03) R = normalize(R + n * (0.03 - rn_up));
            float st = 0.12 * unit + w * 0.010, s = st, prev = 0;
            float3 o = p + n * (0.02 * unit + w * 0.002);
            [loop] for (int k = 0; k < 28; k++) {
                float3 q = project(o + R * s);
                if (q.z <= 0 || any(q.xy < 0) || any(q.xy >= 1)) break;
                float sw = sdepth(q.xy);
                if (sw > 0 && q.z > sw && q.z - sw < st * 2.5 + 0.6 * unit) {
                    float lo = prev, hi = s;
                    [unroll] for (int b = 0; b < 4; b++) {
                        float m = (lo + hi) * 0.5;
                        float3 qm = project(o + R * m);
                        float dm = sdepth(qm.xy);
                        if (dm > 0 && qm.z > dm) hi = m; else lo = m;
                    }
                    q = project(o + R * hi);
                    float2 e = smoothstep(0.0, 0.08, q.xy) * smoothstep(0.0, 0.08, 1 - q.xy);
                    hit = e.x * e.y;
                    float blur = lerp(0.010, 0.0022, puddle);
                    [unroll] for (int j = -2; j <= 2; j++) refl += img.SampleLevel(ls, q.xy + float2(0, j * blur), 0).rgb;
                    refl /= 5;
                    break;
                }
                prev = s;
                st *= 1.14;
                s += st;
            }
        }
        float3 skycol = lerp(amb, cool * (0.20 + amb_l * 0.55), 0.6) * saturate(0.55 + dot(R, upv.xyz));
        skycol *= 1 + 0.9 * kind.y;
        float3 env = lerp(skycol, refl * (1 + 1.6 * smoothstep(0.45, 0.95, dot(refl, lumw()))), hit);
        float strength = ground > 0.5 ? saturate(lerp(0.14 + F * 1.7, 0.42 + F * 1.6, puddle)) : saturate(F * 1.25);
        strength *= lerp(0.55, 1.0, max(flatness, puddle));
        float3 wetc = base * (1 - strength * 0.45) + env * strength;
        // a tight highlight from the sky on the wet, moved by the ripples and the running water
        float3 L = normalize(upv.xyz * 0.75 - dir * 0.35 + rgt.xyz * 0.45);
        float spec = pow(saturate(dot(rn, normalize(L + V))), ground > 0.5 ? 90 : 38);
        wetc += cool * spec * (ground > 0.5 ? 0.22 : 0.20 * near_fade + 0.06) * (0.35 + amb_l);
        // ring crests catch the light
        wetc += cool * rip.z * ground * (0.07 + amb_l * 0.16);
        // rim light on wet edges: figures and ledges stand out
        wetc += cool * pow(1 - saturate(dot(n, V)), 3) * (1 - ground) * (0.10 + amb_l * 0.18) * saturate(1 - dist / 30);
        rgb = lerp(rgb, wetc, wet);
    }
    // storm sky: heavy cloud rolling over
    if (sky && upd > 0.02) {
        float2 cp = float2(dot(dir, rgt.xyz), dot(dir, fwd.xyz)) / (abs(upd) + 0.65);  // flatter near the horizon drew bands across a painted city
        float cl = fbm(cp * 1.7 + float2(t * 0.045, t * 0.02)) * 0.7 + fbm(cp * 4.3 - float2(t * 0.09, 0)) * 0.3;
        float a = smoothstep(0.02, 0.40, upd) * mist;
        rgb *= lerp(1.0, 0.45 + cl * 0.95, a);
        rgb += cool * smoothstep(0.45, 0.85, cl) * (0.05 + flash * 0.85) * a;
    }
    // lightning: a forked bolt in the sky
    if (bolt.w > 0.001 && sky && upd > 0) {
        float2 h = float2(dot(dir, rgt.xyz), dot(dir, fwd.xyz));
        float da = atan2(h.x * bolt.y - h.y * bolt.x, dot(h, bolt.xy));
        float e = upd;
        float path = (fbm(float2(e * 9, bolt.z)) - 0.5) * 0.30 + (vnoise(float2(e * 55, bolt.z + 3)) - 0.5) * 0.030;
        float d = abs(da - path);
        float fork = abs(da - path - (fbm(float2(e * 16, bolt.z + 7)) - 0.5) * 0.45 - (0.35 - e) * 0.35);
        float glow = exp(-d * 420) + exp(-d * 28) * 0.22 + (e < 0.35 ? exp(-fork * 600) * 0.6 : 0);
        rgb += float3(0.82, 0.88, 1.0) * glow * bolt.w * smoothstep(0.0, 0.05, e) * smoothstep(0.85, 0.5, e);
    }
    // mist: banks of spray that drift, thicker with distance and low down
    if (mist > 0.001) {
        float md = min(dist, 260);
        float3 mp = cam.xyz / unit + dir * min(md, 45);
        float2 q = float2(dot(mp, rgt.xyz), dot(mp, fwd.xyz)) * 0.055 + float2(t * 0.16, t * 0.05);
        float bank = 0.45 + 1.1 * fbm(q + dot(mp, upv.xyz) * 0.04);
        float fog = (1 - exp(-max(md - 6 + 3 * kind.y, 0) * 0.017 * (1 + 0.7 * kind.y))) * bank * saturate(1 - upd * 1.6);
        fog = saturate(fog) * (sky ? 0.20 : 0.60) * mist;
        float3 fogc = lerp(amb, cool * (amb_l + 0.14), 0.65) * 1.35 + 0.050;
        rgb = lerp(rgb, fogc + flash * cool * 0.14, fog);
    }
    // far rain
    if (rain > 0.001) {
        float s = 0;
        if (dist > 14) s += sheet(dir, 14, t, 0) * 0.9;
        if (dist > 26) s += sheet(dir, 26, t, 71);
        if (dist > 48) s += sheet(dir, 48, t, 193);
        rgb += cool * s * rain * (0.10 + amb_l * 0.55 + flash * 0.25);
    }
    // the storm's light: cooler and heavier
    float l = dot(rgb, lumw());
    rgb = lerp(rgb, l.xxx * float3(0.86, 0.98, 1.14), 0.16 * wet);
    rgb = lerp(rgb, saturate(rgb) * saturate(rgb) * (3 - 2 * saturate(rgb)), 0.18 * wet);
    // the eye adapts a little: the storm darkens materials, the lamps and glows keep their punch
    rgb *= lerp(1.0, 1.12, wet);
    rgb += max(c.rgb - 0.62, 0) * 0.35 * wet;
    // lightning lights the scene: surfaces that face it flare
    if (flash > 0.001) {
        float3 L = normalize(upv.xyz * 0.6 + rgt.xyz * bolt.x * 0.8 + fwd.xyz * bolt.y * 0.8);
        float lit = flash * (sky ? 0.35 : 0.30 + 0.90 * saturate(dot(n, L))) * (sky ? 1 : saturate(1.25 - dist / 220));
        float3 room = saturate(1 - rgb);
        rgb += (rgb * 1.7 + float3(0.55, 0.66, 0.90) * 0.09) * lit * room * room;
    }
    if (zp.w > 0.5) {
        if (zp.w < 1.5) rgb = lerp(c.rgb, float3(1, 0, 0), mask * 0.7);
        else if (zp.w < 2.5) rgb = n * 0.5 + 0.5;
        else rgb = frac(unproject(i.uv, max(w, 0.001)) / unit);
    }
    return float4(saturate(rgb), c.a);
}

// ---------------------------------------------------------------- streaks
struct D { float4 p : SV_Position; float2 q : TEXCOORD0; float w : TEXCOORD1; float a : TEXCOORD2; float3 col : TEXCOORD3; float age : TEXCOORD4; float seed : TEXCOORD5; };
static const float2 kCorner[6] = {float2(0, -1), float2(1, -1), float2(0, 1), float2(0, 1), float2(1, -1), float2(1, 1)};

D drop_vs(uint vid : SV_VertexID, uint iid : SV_InstanceID) {
    D o = (D)0;
    float unit = upv.w, t = cam.w;
    uint band = iid < 2600 ? 0 : 1;  // near drops and the dense middle distance
    float3 box = band ? float3(30, 18, 30) : float3(9, 8, 9);  // metres: across, up, ahead
    float3 h = float3(hashu(iid * 3u + 1u), hashu(iid * 3u + 2u), hashu(iid * 3u + 3u));
    float speed = 11 + 4 * hashu(iid * 7u + 5u);
    float3 wind = float3(1.6, 0, 0.7);
    bool snow = kind.x > 0.5;
    if (snow) {
        speed = 0.7 + 0.9 * h.y;
        wind = float3(0.5 + sin(t * 0.9 + h.x * 40) * 0.45, 0, 0.25 + cos(t * 0.7 + h.z * 40) * 0.45);
    }
    // the box sits a little ahead of the camera, in the level's own space
    float3 look = normalize(mw.xyz);
    float3 cm = float3(dot(cam.xyz, rgt.xyz), dot(cam.xyz, upv.xyz), dot(cam.xyz, fwd.xyz)) / unit;
    float3 lk = float3(dot(look, rgt.xyz), dot(look, upv.xyz), dot(look, fwd.xyz));
    float3 centre = cm + lk * box * 0.38;
    float3 vel = float3(wind.x, -speed, wind.z);
    float3 lp = centre + (frac(h + (vel * t - centre) / box) - 0.5) * box;
    if (snow) lp = centre + (frac(h + (float3(0.5, vel.y, 0.25) * t + float3(sin(t * 0.9 + h.x * 40), 0, cos(t * 0.7 + h.z * 40)) * 0.4 - centre) / box) - 0.5) * box;
    float3 head = (rgt.xyz * lp.x + upv.xyz * lp.y + fwd.xyz * lp.z) * unit;
    float hl = hashu(iid * 13u + 9u), hw = hashu(iid * 17u + 3u);
    // the rain comes in gusts: thick and thin patches that sweep across the street, the slant swinging with them
    float gust = smoothstep(0.15, 0.85, vnoise(lp.xz * 0.23 - t * float2(1.1, 0.5)));
    float3 wv = (rgt.xyz * vel.x + upv.xyz * vel.y + fwd.xyz * vel.z) * unit;
    float3 lean = (rgt.xyz * (sin(t * 0.53) * 1.1 + gust * 1.8 - 0.9) + fwd.xyz * sin(t * 0.37 + 1.7) * 0.7) * unit;
    if (snow) lean = 0;
    float3 tail = head - (wv + lean - cvel.xyz) * cvel.w * (snow ? 1.0 : 0.45 + 1.5 * hl * hl);
    float3 a = project(head), b = project(tail);
    if (a.z < 0.35 * unit || b.z < 0.35 * unit) { o.p = float4(0, 0, -1, 1); return o; }
    float2 pa = a.xy * scr.zw, pb = b.xy * scr.zw;
    float2 d = pb - pa;
    float len = max(length(d), 1);
    d /= len;
    float2 nrm = float2(-d.y, d.x);
    float depth_m = a.z / unit;
    float width = (band ? 0.0085 : 0.0050) * (0.55 + 1.1 * hw * hw) * rgt.w / depth_m;  // pixels
    float px = scr.w / 720.0;
    float wd = max(width, 0.85 * px + 0.4);
    float alpha = saturate(width / wd + 0.35) * smoothstep(0.35, 1.4, depth_m) * smoothstep(box.z * 0.95, box.z * 0.55, depth_m);
    alpha *= (band ? 0.34 : 0.30) * (0.30 + 1.45 * gust) * (0.55 + 0.9 * hashu(iid * 19u + 1u)) * (1 + 0.3 * kind.y);
    float3 amb = 0;
    float2 mid = saturate((a.xy + b.xy) * 0.5);
    [unroll] for (int k = 0; k < 5; k++) {
        float2 off = k == 0 ? float2(0, 0) : float2((k & 1) ? 1 : -1, (k & 2) ? 1 : -1) * float2(0.035, 0.06);
        float3 s = img.SampleLevel(ls, saturate(mid + off), 0).rgb;
        amb += s * (0.4 + 2.2 * smoothstep(0.4, 0.95, dot(s, lumw())));
    }
    amb /= 5;
    float2 c = kCorner[vid];
    if (snow) {
        if (iid >= 9000) { o.p = float4(0, 0, -1, 1); return o; }
        wd = max((0.011 + 0.014 * h.x) * rgt.w / depth_m, 1.1 * px);
        len = max(len * 0.35, wd);
        pb = pa + d * len;
        alpha = smoothstep(0.35, 1.0, depth_m) * smoothstep(box.z * 0.95, box.z * 0.55, depth_m) * 0.75;
    }
    float2 pos = lerp(pa, pb, c.x) + nrm * c.y * wd + d * (c.x * 2 - 1) * wd * (snow ? 1.0 : 0.5);
    float2 uv = pos / scr.zw;
    o.p = float4(uv * float2(2, -2) + float2(-1, 1), 0.5, 1);
    o.q = c;
    o.w = lerp(a.z, b.z, c.x);
    o.a = alpha * amt.x * (0.75 + 0.5 * h.y);
    o.col = float3(0.50, 0.60, 0.76) * 0.72 + amb * 0.95 + amt.w * 0.25;
    if (snow) o.col = float3(0.82, 0.87, 0.96) + amb * 0.3;
    return o;
}
float drop_cover(D i) {
    float sw = sdepth(i.p.xy / scr.zw);
    float vis = sw > 0 ? saturate((sw - i.w) / (0.12 * upv.w) + 0.5) : 1;
    if (kind.x > 0.5) {
        float2 e = float2(i.q.x * 2 - 1, i.q.y);
        return saturate(i.a * vis * smoothstep(1.0, 0.35, length(e)));
    }
    float across = 1 - i.q.y * i.q.y;
    float along = smoothstep(0, 0.18, i.q.x) * smoothstep(1, 0.35, i.q.x);  // the head is bright, the tail thins out
    return saturate(i.a * vis * across * along * 1.5);
}
float4 drop_ps(D i) : SV_Target {
    float a = drop_cover(i);
    return float4(saturate(i.col) * a, a * 0.75);
}
float4 drop_mask(D i) : SV_Target { return saturate(drop_cover(i) * 4).xxxx; }

// ---------------------------------------------------------------- splashes
D splash_vs(uint vid : SV_VertexID, uint iid : SV_InstanceID) {
    D o = (D)0;
    o.p = float4(0, 0, -1, 1);
    float unit = upv.w, t = cam.w;
    float rate = 3.2 + hashu(iid * 5u + 2u);
    float ph = t * rate + hashu(iid * 11u + 7u);
    uint cyc = uint(floor(ph));
    float2 h = float2(hashu(iid * 131u + cyc * 2u), hashu(iid * 197u + cyc * 2u + 1u));
    float box = 26;
    float3 look = normalize(mw.xyz);
    float2 cm = float2(dot(cam.xyz, rgt.xyz), dot(cam.xyz, fwd.xyz)) / unit;
    float2 lk = float2(dot(look, rgt.xyz), dot(look, fwd.xyz));
    float2 centre = cm + lk * box * 0.40;
    float2 lp = centre + (frac(h - centre / box) - 0.5) * box;
    float top = dot(cam.xyz, upv.xyz) / unit + 0.5;
    float3 column = (rgt.xyz * lp.x + fwd.xyz * lp.y) * unit;
    // walk down the column until it goes behind the scene
    float prev = top, hity = 0;
    bool was_front = false, found = false;
    [loop] for (int k = 0; k < 24; k++) {
        float y = top - (k * 0.22 + k * k * 0.012);
        float3 q = project(column + upv.xyz * y * unit);
        float sw = q.z > 0.3 * unit ? sdepth(q.xy) : 0;
        if (sw <= 0) { was_front = false; continue; }
        if (q.z > sw) {
            if (was_front) {
                float lo = y, hi = prev;
                [unroll] for (int b = 0; b < 6; b++) {
                    float m = (lo + hi) * 0.5;
                    float3 qm = project(column + upv.xyz * m * unit);
                    float dm = sdepth(qm.xy);
                    if (dm > 0 && qm.z > dm) lo = m; else hi = m;
                }
                hity = hi;
                found = true;
            }
            break;
        }
        was_front = true;
        prev = y;
    }
    if (!found) return o;
    float3 p = column + upv.xyz * hity * unit;
    float3 a = project(p);
    float sw = sdepth(a.xy);
    if (sw <= 0 || abs(sw - a.z) > 0.25 * unit + a.z * 0.01) return o;  // an edge, not a floor
    float flatness;
    float3 n = snormal(a.xy, sw, flatness);
    if (dot(n, upv.xyz) < 0.70) return o;
    float depth_m = a.z / unit;
    float size = (0.055 + 0.075 * h.x) * rgt.w / depth_m;  // pixels
    size = max(size, 2.0 * scr.w / 720.0);
    float2 c = kCorner[vid];
    float2 corner = float2(c.x * 2 - 1, (c.y + 1) * 0.5);  // -1..1 across, 0..1 up
    float2 pos = a.xy * scr.zw + float2(corner.x * size, -corner.y * size * 0.85 + size * 0.12);
    o.p = float4(pos / scr.zw * float2(2, -2) + float2(-1, 1), 0.5, 1);
    o.q = corner;
    o.w = a.z - 0.20 * unit;
    o.a = amt.x * smoothstep(30, 14, depth_m) * smoothstep(0.6, 1.8, depth_m) * (0.45 + 0.9 * smoothstep(0.2, 0.8, vnoise(lp * 0.23 - t * float2(1.1, 0.5))));
    o.col = float3(0.45, 0.54, 0.68) + img.SampleLevel(ls, a.xy, 0).rgb * 0.8 + amt.w * 0.5;
    o.age = frac(ph);
    o.seed = h.y;
    return o;
}
float splash_cover(D i) {
    float sw = sdepth(i.p.xy / scr.zw);
    if (sw > 0 && sw < i.w - 0.15 * upv.w) return 0;
    float age = i.age, x = i.q.x, y = i.q.y - 0.12;
    float cov = 0;
    // fine droplets thrown out and falling back, each splash its own shape
    [unroll] for (int k = 0; k < 6; k++) {
        float r = frac(i.seed * (k * 7 + 13.7) + k * 0.37), r2 = frac(i.seed * (k * 3 + 29.3) + k * 0.71);
        float vx = (r - 0.5) * 1.7, vy = 0.7 + r2 * 1.3;
        float2 d = float2(x - vx * age, y - (vy * age - 1.9 * age * age));
        cov += saturate(1 - length(d * float2(1.25, 0.8)) / 0.085) * 0.85;
    }
    // the first instant: a short jet straight up
    cov += saturate(1 - abs(x) / 0.07) * saturate(1 - abs(y - age * 1.6) / 0.28) * saturate(1 - age * 3.2);
    // the ring on the floor
    float2 e = float2(x, y * 3.6) / (0.2 + 0.8 * age);
    cov += saturate(1 - abs(length(e) - 0.85) / 0.16) * 0.42;
    return saturate(cov * (1 - age) * (1 - age * 0.4) * i.a * (0.45 + 0.55 * frac(i.seed * 91.7)));
}
float4 splash_ps(D i) : SV_Target {
    float a = saturate(splash_cover(i) * 1.35);
    return float4(saturate(i.col) * a, a * 0.7);
}
float4 splash_mask(D i) : SV_Target { return saturate(splash_cover(i) * 4).xxxx; }
)";

}  // namespace gpu
