// LOCAL (PON): moving-thing motion vectors and the reactive mask (objmv.h, research/objmv_status.md)
#include "gpu/objmv.h"

#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>

#include "core/log.h"
#include "gpu/shaders.h"

namespace gpu {
namespace {

bool IdentChar(char c) { return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '_'; }

// every read of the constant register file c[...] made a read of cprev[...]
std::string PrevConstants(const std::string& body) {
    std::string out;
    out.reserve(body.size() + body.size() / 8);
    for (size_t i = 0; i < body.size(); i++) {
        if (body[i] == 'c' && i + 1 < body.size() && body[i + 1] == '[' && (i == 0 || !IdentChar(body[i - 1]))) {
            out += "cprev";
            continue;
        }
        out += body[i];
    }
    return out;
}

const char* kVoutClip = "    float2 clipz : SV_ClipDistance0;";
const char* kVoutExtra = "    float4 mvcur : TEXCOORD6;\n    float4 mvprev : TEXCOORD7;\n";

std::string WithMotionVout(std::string s) {
    size_t at = s.find(kVoutClip);
    if (at == std::string::npos) return {};
    s.insert(at, kVoutExtra);
    return s;
}

const char* kMvConstants = "cbuffer MV : register(b2) { float4 cprev[192]; float4 mvp; };\n";

std::string SentinelText() {
    char b[32];
    std::snprintf(b, sizeof b, "%.1f", double(kObjMvSentinel));
    return b;
}

}  // namespace

const ObjMvConfig& ObjMvConfig::Get() {
    static const ObjMvConfig c = [] {
        ObjMvConfig r;
        auto env = [](const char* n) -> const char* { const char* v = std::getenv(n); return v && *v ? v : nullptr; };
        if (const char* v = env("PON_OBJMV")) r.on = std::atoi(v) != 0;
        if (const char* v = env("PON_OBJMVDEBUG")) r.debug = std::atoi(v) != 0;
        if (const char* v = env("PON_OBJMV_REACTIVE")) r.reactive = std::atoi(v) != 0;
        if (const char* v = env("PON_OBJMV_ZFUNC")) r.zequal = std::strcmp(v, "ge") != 0;
        if (const char* v = env("PON_OBJMV_MAXPX")) r.max_px = float(std::atof(v));
        LOGI("objmv: on %d debug %d reactive %d depth test %s max %.2f of the width", int(r.on), int(r.debug), int(r.reactive),
             r.zequal ? "equal" : "greater-equal", double(r.max_px));
        return r;
    }();
    return c;
}

std::string ObjMvVertexHlsl(const std::string& vs) {
    const size_t pro = vs.find("    int a0 = 0;\n");
    const size_t epi = vs.find("    VOut o;\n", pro == std::string::npos ? 0 : pro);
    const size_t ret = vs.rfind("    return o;\n");
    if (pro == std::string::npos || epi == std::string::npos || ret == std::string::npos || ret < epi) return {};
    std::string s = WithMotionVout(vs);
    if (s.empty()) return {};
    // positions moved by the insert above (the struct comes before main)
    const size_t shift = std::strlen(kVoutExtra);
    const size_t p2 = pro + shift, e2 = epi + shift, r2 = ret + shift;
    const std::string body = s.substr(p2, e2 - p2);
    std::string prev = "    precise float4 mv_prev_pos = 0;\n    {\n" + PrevConstants(body) + "        mv_prev_pos = oPos;\n    }\n";
    const std::string tail =
        "    {\n"
        "        float4 mc = oPos, mq = mv_prev_pos;\n"
        "        mc.w = mc.w == 0 ? 1 : magclamp(mc.w);\n"
        "        mq.w = mq.w == 0 ? 1 : magclamp(mq.w);\n"
        "        o.mvcur = float4(mc.xy * mc.w, 0, mc.w);\n"
        "        o.mvprev = float4(mq.xy * mq.w, 0, mq.w);\n"
        "    }\n";
    std::string out = s.substr(0, p2) + prev + s.substr(p2, r2 - p2) + tail + s.substr(r2);
    const size_t vc = out.find("cbuffer VC : register(b0)");
    if (vc == std::string::npos) return {};
    out.insert(vc, kMvConstants);
    return out;
}

std::string ObjMvPixelHlsl(bool dump) {
    std::string s = WithMotionVout(ShaderCommonHead());
    s += kMvConstants;
    s += dump ? "struct MOut { float2 m : SV_Target0; float4 d : SV_Target1; };\n" : "struct MOut { float2 m : SV_Target0; };\n";
    s += "MOut main(VOut i) {\n"
         "    MOut o;\n"
         "    float2 cur = i.mvcur.xy / i.mvcur.w;\n"
         "    float2 prv = i.mvprev.xy / i.mvprev.w;\n"
         "    float2 m = (prv - cur) * mvp.xy;\n"
         "    o.m = all(abs(m) <= mvp.z) ? m : (" + SentinelText() + ").xx;\n";
    if (dump) s += "    o.d = float4(cur, i.mvcur.w, mvp.w);\n";
    s += "    return o;\n}\n";
    return s;
}

std::string ObjMvSentinelHlsl(bool dump) {
    std::string s = ShaderCommonHead();
    s += kMvConstants;
    s += dump ? "struct MOut { float2 m : SV_Target0; float4 d : SV_Target1; };\n" : "struct MOut { float2 m : SV_Target0; };\n";
    s += "MOut main(VOut i) {\n    MOut o;\n    o.m = (" + SentinelText() + ").xx;\n";
    if (dump) s += "    o.d = float4(i.pos.xy, 0, -mvp.w);\n";
    s += "    return o;\n}\n";
    return s;
}

std::string ObjMvReactiveHlsl(const std::string& ps, int mode, bool alpha_scaled) {
    const char* ret = "return outc;\n}\n";
    size_t at = ps.rfind(ret);
    if (at == std::string::npos) return {};
    std::string v = mode == 0 ? "outc.a" : alpha_scaled ? "max(outc.r, max(outc.g, outc.b)) * outc.a" : "max(outc.r, max(outc.g, outc.b))";
    std::string s = ps;
    s.replace(at, std::strlen(ret), "return float4(saturate(" + v + "), 0, 0, 0);\n}\n");
    return s;
}

const ObjMvMatcher::Regs* ObjMvMatcher::Match(uint64_t key, const Regs& vsc, uint32_t& ordinal, float& distance) {
    stats.draws++;
    auto& list = cur_[key];
    ordinal = uint32_t(list.size());
    list.push_back({vsc, false});
    distance = 0;
    auto it = prev_.find(key);
    if (it == prev_.end()) {
        stats.unmatched++;
        return nullptr;
    }
    auto& p = it->second;
    if (p.size() == 1) {
        if (p[0].used) {
            stats.unmatched++;
            return nullptr;
        }
        p[0].used = true;
        stats.matched++;
        return &p[0].vsc;
    }
    // several draws of the same mesh (the Smith army): the one whose constants are nearest, so a change in draw order
    // (sorting by distance) does not swap two characters' motion
    stats.multi++;
    int best = -1;
    float best_d = 0;
    for (size_t i = 0; i < p.size(); i++) {
        if (p[i].used) continue;
        float d = 0;
        const float* a = &p[i].vsc[0][0];
        const float* b = &vsc[0][0];
        for (size_t n = 0; n < 192 * 4; n++) {
            const float x = std::fabs(a[n] - b[n]);
            d += x == x ? x : 1e6f;  // a NaN counts as far
        }
        if (best < 0 || d < best_d) best = int(i), best_d = d;
    }
    if (best < 0) {
        stats.unmatched++;
        return nullptr;
    }
    if (uint32_t(best) != ordinal) stats.reordered++;
    p[size_t(best)].used = true;
    distance = best_d;
    stats.matched++;
    return &p[size_t(best)].vsc;
}

void ObjMvMatcher::EndFrame(bool real) {
    if (real) {
        prev_.swap(cur_);
        last_stats = stats;
    } else {
        for (auto& [k, v] : prev_)
            for (auto& e : v) e.used = false;
    }
    cur_.clear();
    stats = {};
}

void ObjMvMatcher::Reset() {
    prev_.clear();
    cur_.clear();
    stats = {};
}

}  // namespace gpu
