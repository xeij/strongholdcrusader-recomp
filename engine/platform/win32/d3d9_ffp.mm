// Direct3D 9's fixed-function pipeline as shaders: draws without a vertex or
// pixel shader (Stronghold 2's menus and interface, FVF vertices) get
// vs_2_0 / ps_2_0 bytecode generated from the device's state, which the
// renderer then translates like the game's own shaders (d3d9_metal.mm).
//
// Covered: transformed (XYZRHW) and untransformed positions (world, view and
// projection), vertex colours, texture coordinates by TEXCOORDINDEX, the
// texture stage combiners (the usual operations and arguments), the texture
// factor and specular add. Not covered: lighting and materials (vertices
// without colour are white), fog, texture transforms and generated texture
// coordinates, point sprites, vertex blending.
#include <algorithm>
#include <cstring>
#include <map>
#include <mutex>

#include "d3d9_internal.h"

namespace scimitar::win32::d3d9 {

namespace {

// Bytecode tokens.
enum { MOV = 1, ADD = 2, MAD = 4, MUL = 5, RCP = 6, DP3 = 8, LRP = 18, M4X4 = 20, DCL = 31, TEX = 66, DEF = 81 };
enum { TEMP = 0, INPUT = 1, CONST = 2, TEXTURE = 3, RASTOUT = 4, ATTROUT = 5, TEXCRDOUT = 6, COLOROUT = 8,
       SAMPLER = 10 };
constexpr uint32_t kXYZW = 0xe4, kWWWW = 0xff, kXXXX = 0x00;

uint32_t reg(int type, int num) {
    return 0x80000000u | (uint32_t)(num & 0x7ff) | (uint32_t)(type & 7) << 28 | (uint32_t)(type & 0x18) << 8;
}
uint32_t dst(int type, int num, uint32_t mask = 0xf) { return reg(type, num) | mask << 16; }
uint32_t src(int type, int num, uint32_t swizzle = kXYZW, uint32_t mod = 0) {
    return reg(type, num) | swizzle << 16 | mod << 24;
}

struct Code {
    std::vector<uint32_t> t;
    void op(int code, std::initializer_list<uint32_t> args) {
        t.push_back((uint32_t)code | (uint32_t)args.size() << 24);
        t.insert(t.end(), args);
    }
    void def(int num, float x, float y, float z, float w) {
        const float v[4] = {x, y, z, w};
        uint32_t b[4];
        std::memcpy(b, v, 16);
        op(DEF, {dst(CONST, num), b[0], b[1], b[2], b[3]});
    }
};

Shader* make(bool vertex, Code& code) {
    auto* s = new Shader;  // kept: one per state, never released
    s->vertex = vertex;
    s->tokens.push_back(vertex ? 0xfffe0200u : 0xffff0200u);
    s->tokens.insert(s->tokens.end(), code.t.begin(), code.t.end());
    s->tokens.push_back(0x0000ffffu);
    return s;
}

// The declaration's inputs the fixed-function vertex shader reads.
struct Inputs {
    bool transformed = false, position = false, color0 = false, color1 = false;
    uint32_t texcoords = 0;  // bit per set
};
Inputs inputs(const Declaration* decl) {
    Inputs in;
    for (size_t k = 0; k + 8 <= decl->elements.size(); k += 8) {
        const uint8_t* e = &decl->elements[k];
        if (e[0] == 0xff) break;
        const int usage = e[6], index = e[7];
        if (usage == 0 && index == 0) in.position = true;
        if (usage == 9) in.position = in.transformed = true;
        if (usage == 10 && index == 0) in.color0 = true;
        if (usage == 10 && index == 1) in.color1 = true;
        if (usage == 5 && index < 8) in.texcoords |= 1u << index;
    }
    return in;
}

// Input registers: v0 position, v1 and v2 colours, v3+n texture coordinates.
// Constants: c0-c3 world-view-projection (transposed), c4 and c5 the
// viewport scale and offset for transformed vertices.
Shader* build_vertex(const Inputs& in) {
    Code c;
    c.def(6, 1, 1, 1, 1);
    c.def(7, 0, 0, 0, 0);
    c.op(DCL, {0x80000000u | (in.transformed ? 9u : 0u), dst(INPUT, 0)});
    if (in.color0) c.op(DCL, {0x80000000u | 10u, dst(INPUT, 1)});
    if (in.color1) c.op(DCL, {0x80000000u | 10u | 1u << 16, dst(INPUT, 2)});
    for (int n = 0; n < 8; n++)
        if (in.texcoords >> n & 1) c.op(DCL, {0x80000000u | 5u | (uint32_t)n << 16, dst(INPUT, 3 + n)});
    if (in.transformed) {
        // Screen pixels to clip space, w = 1/rhw so interpolation stays perspective-correct.
        c.op(MAD, {dst(TEMP, 0, 0x3), src(INPUT, 0), src(CONST, 4), src(CONST, 5)});
        c.op(MOV, {dst(TEMP, 0, 0x4), src(INPUT, 0)});
        c.op(MOV, {dst(TEMP, 0, 0x8), src(CONST, 6)});
        c.op(RCP, {dst(TEMP, 1, 0x1), src(INPUT, 0, kWWWW)});
        c.op(MUL, {dst(RASTOUT, 0), src(TEMP, 0), src(TEMP, 1, kXXXX)});
    } else {
        c.op(M4X4, {dst(RASTOUT, 0), src(INPUT, 0), src(CONST, 0)});
    }
    c.op(MOV, {dst(ATTROUT, 0), in.color0 ? src(INPUT, 1) : src(CONST, 6)});
    c.op(MOV, {dst(ATTROUT, 1), in.color1 ? src(INPUT, 2) : src(CONST, 7)});
    for (int n = 0; n < 8; n++)
        if (in.texcoords >> n & 1) c.op(MOV, {dst(TEXCRDOUT, n), src(INPUT, 3 + n)});
    return make(true, c);
}

// D3DTSS indices in Device::stage_state, and D3DTA arguments.
enum { COLOROP = 1, COLORARG1, COLORARG2, ALPHAOP, ALPHAARG1, ALPHAARG2, TEXCOORDINDEX = 11, COLORARG0 = 26,
       ALPHAARG0 = 27, TSS_CONSTANT = 32 };
enum { TA_DIFFUSE, TA_CURRENT, TA_TEXTURE, TA_TFACTOR, TA_SPECULAR, TA_TEMP, TA_CONSTANT };

// The pixel shader's state: per stage its operations and arguments, until the
// first disabled colour operation.
struct PixelKey {
    uint32_t stage[8][7] = {};  // colorop, arg1, arg2, alphaop, arg1, arg2, (arg0 color | arg0 alpha << 8 | texcoord << 16)
    uint32_t stages = 0, specular = 0;
    bool operator<(const PixelKey& o) const { return std::memcmp(this, &o, sizeof *this) < 0; }
};
PixelKey pixel_key(const Device* d) {
    PixelKey k;
    for (uint32_t s = 0; s < 8; s++) {
        const uint32_t* ss = d->stage_state[s];
        if (ss[COLOROP] <= 1) break;  // D3DTOP_DISABLE
        k.stage[s][0] = ss[COLOROP], k.stage[s][1] = ss[COLORARG1], k.stage[s][2] = ss[COLORARG2];
        k.stage[s][3] = ss[ALPHAOP], k.stage[s][4] = ss[ALPHAARG1], k.stage[s][5] = ss[ALPHAARG2];
        k.stage[s][6] = (ss[COLORARG0] & 0xff) | (ss[ALPHAARG0] & 0xff) << 8 | (ss[TEXCOORDINDEX] & 7) << 16;
        // A stage reading a texture it does not have passes the previous
        // stage's result on (Direct3D's default argument is then the diffuse
        // colour; wined3d does the same). Stronghold 2's build-mode tile
        // markers get their translucency from the vertex alpha this way.
        auto reads_texture = [](uint32_t op, uint32_t a1, uint32_t a2, uint32_t a0) {
            if (op == 13 || op == 15) return true;  // BLENDTEXTUREALPHA(PM)
            const bool u0 = op == 25 || op == 26;  // MULTIPLYADD, LERP
            return (op != 3 && (a1 & 0xf) == TA_TEXTURE) || (op != 2 && (a2 & 0xf) == TA_TEXTURE) ||
                   (u0 && (a0 & 0xf) == TA_TEXTURE);
        };
        if (!d->textures[s]) {
            uint32_t* st = k.stage[s];
            if (reads_texture(st[0], st[1], st[2], st[6] & 0xff)) st[0] = 2, st[1] = TA_CURRENT;
            if (st[3] > 1 && reads_texture(st[3], st[4], st[5], st[6] >> 8 & 0xff)) st[3] = 2, st[4] = TA_CURRENT;
        }
        k.stages = s + 1;
    }
    k.specular = d->render_state[29] != 0;  // SPECULARENABLE
    return k;
}

// Registers: r0 current, r1 temp, r2+s stage s's texture, r10-r13 scratch;
// c0 the texture factor, c1+s stage s's constant, c20 (1,1,1,1), c21 0.5.
Shader* build_pixel(const PixelKey& k) {
    Code c;
    c.def(20, 1, 1, 1, 1);
    c.def(21, 0.5f, 0.5f, 0.5f, 0.5f);
    c.op(DCL, {0x80000000u, dst(INPUT, 0)});
    c.op(DCL, {0x80000000u, dst(INPUT, 1)});
    auto uses_texture = [&](uint32_t s) {
        const uint32_t* st = k.stage[s];
        for (int a : {1, 2, 4, 5})
            if ((st[a] & 0xf) == TA_TEXTURE) return true;
        const uint32_t op = st[0];
        return op == 13 || op == 15 || ((st[6] & 0xf) == TA_TEXTURE) || ((st[6] >> 8 & 0xf) == TA_TEXTURE);
    };
    uint32_t declared_t = 0;
    for (uint32_t s = 0; s < k.stages; s++)
        if (uses_texture(s)) {
            const int tc = (int)(k.stage[s][6] >> 16 & 7);
            if (!(declared_t >> tc & 1)) c.op(DCL, {0x80000000u, dst(TEXTURE, tc)}), declared_t |= 1u << tc;
            c.op(DCL, {0x80000000u | 2u << 27, dst(SAMPLER, (int)s)});
        }
    c.op(MOV, {dst(TEMP, 0), src(INPUT, 0)});  // current starts as the diffuse colour
    c.op(MOV, {dst(TEMP, 1), src(CONST, 20, kXYZW, 0)});
    for (uint32_t s = 0; s < k.stages; s++)
        if (uses_texture(s))
            c.op(TEX, {dst(TEMP, 2 + (int)s), src(TEXTURE, (int)(k.stage[s][6] >> 16 & 7)), src(SAMPLER, (int)s)});

    // An argument into scratch register `r`, with its modifiers.
    auto arg = [&](uint32_t s, uint32_t a, int r) -> uint32_t {
        int type = TEMP, num = 0;
        switch (a & 0xf) {
        case TA_DIFFUSE: type = INPUT, num = 0; break;
        case TA_CURRENT: type = TEMP, num = s ? 0 : -1; break;
        case TA_TEXTURE: type = TEMP, num = 2 + (int)s; break;
        case TA_TFACTOR: type = CONST, num = 0; break;
        case TA_SPECULAR: type = INPUT, num = 1; break;
        case TA_TEMP: type = TEMP, num = 1; break;
        case TA_CONSTANT: type = CONST, num = 1 + (int)s; break;
        }
        if (num < 0) type = INPUT, num = 0;  // stage 0's current is the diffuse colour
        const uint32_t swz = (a & 0x20) ? kWWWW : kXYZW;  // D3DTA_ALPHAREPLICATE
        if (a & 0x10) {  // D3DTA_COMPLEMENT: 1 - x
            c.op(ADD, {dst(TEMP, r), src(CONST, 20), src(type, num, swz, 1)});
            return src(TEMP, r);
        }
        return src(type, num, swz);
    };
    // One combiner: result into r12 (colour) or r13 (alpha), written with `mask`.
    auto combine = [&](uint32_t s, uint32_t op, uint32_t a1, uint32_t a2, uint32_t a0, int out, uint32_t mask) {
        const uint32_t x = arg(s, a1, 10), y = arg(s, a2, 11);
        const uint32_t d = dst(TEMP, out, mask);
        auto alpha_of = [&](int type, int num) { return src(type, num, kWWWW); };
        switch (op) {
        case 2: c.op(MOV, {d, x}); break;  // SELECTARG1
        case 3: c.op(MOV, {d, y}); break;  // SELECTARG2
        case 5: case 6:                    // MODULATE2X, 4X
            c.op(MUL, {d, x, y});
            c.op(ADD, {d, src(TEMP, out), src(TEMP, out)});
            if (op == 6) c.op(ADD, {d, src(TEMP, out), src(TEMP, out)});
            break;
        case 7: c.op(ADD, {d, x, y}); break;  // ADD
        case 8: case 9:  // ADDSIGNED (2X): x + y - 0.5
            c.op(ADD, {d, x, y});
            c.op(ADD, {d, src(TEMP, out), src(CONST, 21, kXYZW, 1)});
            if (op == 9) c.op(ADD, {d, src(TEMP, out), src(TEMP, out)});
            break;
        case 10: c.op(ADD, {d, x, y | 1u << 24}); break;  // SUBTRACT: x - y
        case 12: c.op(LRP, {d, alpha_of(INPUT, 0), x, y}); break;  // BLENDDIFFUSEALPHA
        case 13: c.op(LRP, {d, alpha_of(TEMP, 2 + (int)s), x, y}); break;  // BLENDTEXTUREALPHA
        case 14: c.op(LRP, {d, alpha_of(CONST, 0), x, y}); break;  // BLENDFACTORALPHA
        case 16: c.op(LRP, {d, s ? alpha_of(TEMP, 0) : alpha_of(INPUT, 0), x, y}); break;  // BLENDCURRENTALPHA
        case 25: c.op(MAD, {d, x, y, arg(s, a0, 10)}); break;  // MULTIPLYADD: arg0 + x*y
        case 26: c.op(LRP, {d, arg(s, a0, 10), x, y}); break;  // LERP: arg0 ? x : y
        default: c.op(MUL, {d, x, y}); break;  // MODULATE, and what is not covered
        }
    };
    for (uint32_t s = 0; s < k.stages; s++) {
        const uint32_t* st = k.stage[s];
        combine(s, st[0], st[1], st[2], st[6] & 0xff, 12, 0x7);
        const uint32_t aop = st[3] <= 1 ? 2 : st[3];  // alpha disabled: keeps current
        combine(s, aop, st[3] <= 1 ? TA_CURRENT : st[4], st[5], st[6] >> 8 & 0xff, 13, 0x8);
        c.op(MOV, {dst(TEMP, 0, 0x7), src(TEMP, 12)});
        c.op(MOV, {dst(TEMP, 0, 0x8), src(TEMP, 13)});
    }
    if (k.specular) c.op(ADD, {dst(TEMP, 0, 0x7), src(TEMP, 0), src(INPUT, 1)});
    c.op(MOV, {dst(COLOROUT, 0), src(TEMP, 0)});
    return make(false, c);
}

std::mutex g_lock;

}  // namespace

Shader* ffp_vertex_shader(const Declaration* decl) {
    static std::map<const Declaration*, Shader*> made;
    std::lock_guard<std::mutex> l(g_lock);
    Shader*& s = made[decl];
    if (!s) s = build_vertex(inputs(decl));
    return s;
}

void ffp_vertex_constants(const Device* d, const Declaration* decl, std::vector<float>& c) {
    // world * view * projection, rows as D3D multiplies (v * M), transposed for m4x4.
    const float* m[3] = {d->transforms[256], d->transforms[2], d->transforms[3]};
    float wvp[16], t[16];
    std::memcpy(wvp, m[0], 64);
    for (int k = 1; k < 3; k++) {
        for (int i = 0; i < 4; i++)
            for (int j = 0; j < 4; j++) {
                float x = 0;
                for (int n = 0; n < 4; n++) x += wvp[4 * i + n] * m[k][4 * n + j];
                t[4 * i + j] = x;
            }
        std::memcpy(wvp, t, 64);
    }
    for (int i = 0; i < 4; i++)
        for (int j = 0; j < 4; j++) c[4 * i + j] = wvp[4 * j + i];
    (void)decl;
    // Transformed vertices: x' = x * 2/W - 1 - 2X/W, y' = 1 + 2Y/H - y * 2/H.
    const float vx = (float)d->viewport[0], vy = (float)d->viewport[1];
    const float vw = (float)std::max(d->viewport[2], 1u), vh = (float)std::max(d->viewport[3], 1u);
    const float scale[4] = {2 / vw, -2 / vh, 0, 0}, offset[4] = {-1 - 2 * vx / vw, 1 + 2 * vy / vh, 0, 0};
    std::memcpy(&c[16], scale, 16);
    std::memcpy(&c[20], offset, 16);
}

Shader* ffp_pixel_shader(const Device* d) {
    static std::map<PixelKey, Shader*> made;
    const PixelKey k = pixel_key(d);
    std::lock_guard<std::mutex> l(g_lock);
    Shader*& s = made[k];
    if (!s) s = build_pixel(k);
    return s;
}

void ffp_pixel_constants(const Device* d, std::vector<float>& c) {
    auto color = [&](uint32_t v, float* out) {  // D3DCOLOR (ARGB) as rgba
        out[0] = (v >> 16 & 0xff) / 255.0f, out[1] = (v >> 8 & 0xff) / 255.0f;
        out[2] = (v & 0xff) / 255.0f, out[3] = (v >> 24) / 255.0f;
    };
    color(d->render_state[60], &c[0]);  // TEXTUREFACTOR
    for (int s = 0; s < 8; s++) color(d->stage_state[s][TSS_CONSTANT], &c[4 * (1 + s)]);
}

}  // namespace scimitar::win32::d3d9
