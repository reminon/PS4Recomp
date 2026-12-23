// RectList support for the Vulkan renderer.
//
// A RectList draw gives 3 vertices per rectangle; the GPU makes the 4th. Vulkan has no rectangle primitive, so a geometry
// shader is generated from the vertex shader's SPIR-V: it receives each triangle, finds the corner (the vertex that shares x
// with one of the other two and y with the other, vertex 0 if none does), and emits a triangle strip of the corner, the two
// other vertices and the 4th vertex = the sum of the other two minus the corner. The position and every vertex shader
// output that is a float is extended the same way; integer and flat outputs are copied from vertex 0. The vertex shader is
// used unchanged, so the fragment shader links as it does for ordinary triangles.
#pragma once

#include <stdint.h>
#include <string.h>

#include <initializer_list>
#include <map>
#include <string>
#include <vector>

namespace ps4rect {

namespace spv {
enum : uint32_t {
    OpEntryPoint = 15, OpExecutionMode = 16, OpCapability = 17, OpTypeVoid = 19, OpTypeBool = 20, OpTypeInt = 21,
    OpTypeFloat = 22, OpTypeVector = 23, OpTypeArray = 28, OpTypeStruct = 30, OpTypePointer = 32, OpTypeFunction = 33,
    OpConstant = 43, OpFunction = 54, OpFunctionEnd = 56, OpVariable = 59, OpLoad = 61, OpStore = 62, OpAccessChain = 65,
    OpDecorate = 71, OpMemberDecorate = 72, OpCompositeExtract = 81, OpFAdd = 129, OpFMul = 133, OpVectorTimesScalar = 142,
    OpLogicalOr = 166, OpLogicalAnd = 167, OpLogicalNot = 168, OpSelect = 169, OpSGreaterThanEqual = 175, OpFOrdEqual = 180,
    OpISub = 130, OpIAdd = 128, OpEmitVertex = 218, OpEndPrimitive = 219, OpLabel = 248, OpReturn = 253, OpMemoryModel = 14,
};
constexpr uint32_t kInput = 1, kOutput = 3, kFunction = 7;
constexpr uint32_t kDecBlock = 2, kDecBuiltIn = 11, kDecNoPerspective = 13, kDecFlat = 14, kDecCentroid = 16, kDecSample = 17,
                   kDecLocation = 30, kDecComponent = 31;
} // namespace spv

class RectGeometryBuilder {
public:
    // Builds the geometry shader for the vertex shader `vs`. Returns false and sets *why when the vertex shader has an
    // output that cannot be extended to the 4th vertex (the draw is then skipped, and says why).
    bool Build(const uint32_t* vs, size_t nwords, std::vector<uint32_t>* out, std::string* why);

private:
    struct Inst { uint32_t op; const uint32_t* w; uint32_t n; }; // w[0] is the first word after the opcode word
    struct Out { uint32_t loc, comp, type_vs; bool flat, noperspective, centroid, sample; };

    uint32_t Id() { return next_++; }
    void Emit(std::vector<uint32_t>& v, uint32_t op, std::initializer_list<uint32_t> ops) {
        v.push_back(((uint32_t)(ops.size() + 1) << 16) | op);
        v.insert(v.end(), ops.begin(), ops.end());
    }
    void EmitV(std::vector<uint32_t>& v, uint32_t op, const std::vector<uint32_t>& ops) {
        v.push_back(((uint32_t)(ops.size() + 1) << 16) | op);
        v.insert(v.end(), ops.begin(), ops.end());
    }

    uint32_t Bool() { if (!bool_) { bool_ = Id(); Emit(types_, spv::OpTypeBool, {bool_}); } return bool_; }
    uint32_t Scalar(uint32_t op, uint32_t width, uint32_t sign) {
        const uint64_t key = ((uint64_t)op << 40) | ((uint64_t)width << 8) | sign;
        auto it = scalars_.find(key);
        if (it != scalars_.end()) return it->second;
        const uint32_t id = Id();
        if (op == spv::OpTypeFloat) Emit(types_, op, {id, width});
        else Emit(types_, op, {id, width, sign});
        return scalars_[key] = id;
    }
    uint32_t Float() { return Scalar(spv::OpTypeFloat, 32, 0); }
    uint32_t Int() { return Scalar(spv::OpTypeInt, 32, 1); }
    uint32_t Vec(uint32_t comp, uint32_t n) {
        const uint64_t key = ((uint64_t)comp << 8) | n;
        auto it = vecs_.find(key);
        if (it != vecs_.end()) return it->second;
        const uint32_t id = Id();
        Emit(types_, spv::OpTypeVector, {id, comp, n});
        return vecs_[key] = id;
    }
    uint32_t Ptr(uint32_t sc, uint32_t t) {
        const uint64_t key = ((uint64_t)sc << 32) | t;
        auto it = ptrs_.find(key);
        if (it != ptrs_.end()) return it->second;
        const uint32_t id = Id();
        Emit(types_, spv::OpTypePointer, {id, sc, t});
        return ptrs_[key] = id;
    }
    uint32_t ArrayOf(uint32_t t, uint32_t len_const) {
        const uint64_t key = ((uint64_t)t << 32) | len_const;
        auto it = arrays_.find(key);
        if (it != arrays_.end()) return it->second;
        const uint32_t id = Id();
        Emit(types_, spv::OpTypeArray, {id, t, len_const});
        return arrays_[key] = id;
    }
    uint32_t ConstI(int32_t v) {
        auto it = consts_.find((uint64_t)(uint32_t)v | (1ull << 40));
        if (it != consts_.end()) return it->second;
        const uint32_t id = Id();
        Emit(types_, spv::OpConstant, {Int(), id, (uint32_t)v});
        return consts_[(uint64_t)(uint32_t)v | (1ull << 40)] = id;
    }
    uint32_t ConstU(uint32_t v) {
        auto it = consts_.find((uint64_t)v | (2ull << 40));
        if (it != consts_.end()) return it->second;
        const uint32_t id = Id();
        Emit(types_, spv::OpConstant, {Scalar(spv::OpTypeInt, 32, 0), id, v});
        return consts_[(uint64_t)v | (2ull << 40)] = id;
    }
    uint32_t ConstF(float f) {
        uint32_t bits;
        memcpy(&bits, &f, 4);
        auto it = consts_.find((uint64_t)bits | (3ull << 40));
        if (it != consts_.end()) return it->second;
        const uint32_t id = Id();
        Emit(types_, spv::OpConstant, {Float(), id, bits});
        return consts_[(uint64_t)bits | (3ull << 40)] = id;
    }

    // The type of the vertex shader with this id, rebuilt in the new module. Returns 0 for a type that cannot be extended.
    uint32_t Map(uint32_t vs_id, bool* is_float, uint32_t* ncomp);

    uint32_t next_ = 1;
    uint32_t bool_ = 0;
    std::map<uint64_t, uint32_t> scalars_, vecs_, ptrs_, arrays_, consts_;
    std::vector<uint32_t> types_;
    std::map<uint32_t, Inst> vs_types_;
};

inline uint32_t RectGeometryBuilder::Map(uint32_t id, bool* is_float, uint32_t* ncomp) {
    auto it = vs_types_.find(id);
    if (it == vs_types_.end()) return 0;
    const Inst& t = it->second;
    if (t.op == spv::OpTypeFloat) {
        if (t.w[0] != 32) return 0;
        *is_float = true;
        *ncomp = 1;
        return Float();
    }
    if (t.op == spv::OpTypeInt) {
        if (t.w[0] != 32) return 0;
        *is_float = false;
        *ncomp = 1;
        return Scalar(spv::OpTypeInt, 32, t.w[1]);
    }
    if (t.op == spv::OpTypeVector) {
        bool f;
        uint32_t n;
        const uint32_t c = Map(t.w[0], &f, &n);
        if (!c || n != 1) return 0;
        *is_float = f;
        *ncomp = t.w[1];
        return Vec(c, t.w[1]);
    }
    return 0;
}

inline bool RectGeometryBuilder::Build(const uint32_t* vs, size_t nwords, std::vector<uint32_t>* out, std::string* why) {
    if (nwords < 6 || vs[0] != 0x07230203u) { *why = "invalid vertex SPIR-V"; return false; }
    std::map<uint32_t, std::vector<std::pair<uint32_t, uint32_t>>> deco; // id -> (decoration, first operand)
    std::map<uint32_t, uint32_t> ptr_pointee, ptr_class;
    struct Var { uint32_t id, type; };
    std::vector<Var> out_vars;
    for (size_t i = 5; i < nwords;) {
        const uint32_t op = vs[i] & 0xFFFF, n = vs[i] >> 16;
        if (!n || i + n > nwords) { *why = "invalid vertex SPIR-V"; return false; }
        switch (op) {
        case spv::OpTypeFloat: case spv::OpTypeInt: case spv::OpTypeVector: case spv::OpTypeStruct: case spv::OpTypeArray:
        case spv::OpTypeBool: vs_types_[vs[i + 1]] = Inst{op, vs + i + 2, n - 2}; break;
        case spv::OpTypePointer: ptr_class[vs[i + 1]] = vs[i + 2]; ptr_pointee[vs[i + 1]] = vs[i + 3]; break;
        case spv::OpVariable:
            if (n >= 4 && vs[i + 3] == spv::kOutput) out_vars.push_back({vs[i + 2], vs[i + 1]});
            break;
        case spv::OpDecorate: if (n >= 3) deco[vs[i + 1]].push_back({vs[i + 2], n > 3 ? vs[i + 3] : 0}); break;
        default: break;
        }
        i += n;
    }
    // ids 1..bound-1 belong to the vertex shader: the new module numbers its own from 1, nothing is shared.
    std::vector<Out> outs;
    for (const Var& v : out_vars) {
        const auto d = deco.find(v.id);
        bool builtin = false, flat = false, np = false, cen = false, smp = false;
        uint32_t loc = ~0u, comp = 0;
        if (d != deco.end())
            for (auto& kv : d->second) {
                if (kv.first == spv::kDecBuiltIn) builtin = true;
                else if (kv.first == spv::kDecLocation) loc = kv.second;
                else if (kv.first == spv::kDecComponent) comp = kv.second;
                else if (kv.first == spv::kDecFlat) flat = true;
                else if (kv.first == spv::kDecNoPerspective) np = true;
                else if (kv.first == spv::kDecCentroid) cen = true;
                else if (kv.first == spv::kDecSample) smp = true;
            }
        if (builtin) continue;
        const uint32_t pointee = ptr_pointee.count(v.type) ? ptr_pointee[v.type] : 0;
        auto tt = vs_types_.find(pointee);
        if (tt != vs_types_.end() && tt->second.op == spv::OpTypeStruct) continue; // the gl_PerVertex block
        if (loc == ~0u) continue;
        outs.push_back({loc, comp, pointee, flat, np, cen, smp});
    }

    // ---- the new module
    std::vector<uint32_t> annot, globals, body;
    const uint32_t f32 = Float(), i32 = Int(), vec4 = Vec(f32, 4), vec2 = Vec(f32, 2);
    const uint32_t bvec2 = [&] { const uint32_t id = Id(); Emit(types_, spv::OpTypeVector, {id, Bool(), 2}); return id; }();
    const uint32_t void_t = Id();
    Emit(types_, spv::OpTypeVoid, {void_t});
    const uint32_t fn_t = Id();
    Emit(types_, spv::OpTypeFunction, {fn_t, void_t});
    // gl_PerVertex { vec4 Position } as an input array of 3 and as an output
    const uint32_t pv = Id();
    Emit(types_, spv::OpTypeStruct, {pv, vec4});
    const uint32_t pv_arr = ArrayOf(pv, ConstU(3));
    Emit(annot, spv::OpDecorate, {pv, spv::kDecBlock});
    Emit(annot, spv::OpMemberDecorate, {pv, 0, spv::kDecBuiltIn, 0});
    const uint32_t in_pv = Id(), out_pv = Id();
    Emit(globals, spv::OpVariable, {Ptr(spv::kInput, pv_arr), in_pv, spv::kInput});
    Emit(globals, spv::OpVariable, {Ptr(spv::kOutput, pv), out_pv, spv::kOutput});
    std::vector<uint32_t> ifaces{in_pv, out_pv};

    struct Attr { uint32_t in_var, out_var, type, ncomp; bool is_float, flat; };
    std::vector<Attr> attrs;
    for (const Out& o : outs) {
        bool f = false;
        uint32_t n = 0;
        const uint32_t t = Map(o.type_vs, &f, &n);
        if (!t) { *why = "a vertex shader output is neither a float nor a 32-bit integer (location " + std::to_string(o.loc) + ")"; return false; }
        const uint32_t iv = Id(), ov = Id();
        Emit(globals, spv::OpVariable, {Ptr(spv::kInput, ArrayOf(t, ConstU(3))), iv, spv::kInput});
        Emit(globals, spv::OpVariable, {Ptr(spv::kOutput, t), ov, spv::kOutput});
        Emit(annot, spv::OpDecorate, {iv, spv::kDecLocation, o.loc});
        Emit(annot, spv::OpDecorate, {ov, spv::kDecLocation, o.loc});
        if (o.comp) {
            Emit(annot, spv::OpDecorate, {iv, spv::kDecComponent, o.comp});
            Emit(annot, spv::OpDecorate, {ov, spv::kDecComponent, o.comp});
        }
        const bool flat = o.flat || !f;
        if (flat) Emit(annot, spv::OpDecorate, {ov, spv::kDecFlat});
        if (o.noperspective) Emit(annot, spv::OpDecorate, {ov, spv::kDecNoPerspective});
        if (o.centroid) Emit(annot, spv::OpDecorate, {ov, spv::kDecCentroid});
        if (o.sample) Emit(annot, spv::OpDecorate, {ov, spv::kDecSample});
        ifaces.push_back(iv);
        ifaces.push_back(ov);
        attrs.push_back({iv, ov, t, n, f, flat});
    }
    const uint32_t c0 = ConstI(0), c1 = ConstI(1), c2 = ConstI(2), c3 = ConstI(3);
    const uint32_t fone = ConstF(1.f), fmone = ConstF(-1.f);
    const uint32_t pvec4_in = Ptr(spv::kInput, vec4), pvec4_out = Ptr(spv::kOutput, vec4);

    const uint32_t main_fn = Id();
    Emit(body, spv::OpFunction, {void_t, main_fn, 0, fn_t});
    Emit(body, spv::OpLabel, {Id()});
    auto load_pos = [&](uint32_t idx_id) {
        const uint32_t p = Id(), v = Id();
        Emit(body, spv::OpAccessChain, {pvec4_in, p, in_pv, idx_id, c0});
        Emit(body, spv::OpLoad, {vec4, v, p});
        return v;
    };
    uint32_t pos[3];
    pos[0] = load_pos(c0);
    pos[1] = load_pos(c1);
    pos[2] = load_pos(c2);
    // eq[i] = (pos[i].xy == pos[(i + 1) % 3].xy), per component
    uint32_t eqx[3], eqy[3];
    uint32_t pxy[3];
    for (int i = 0; i < 3; ++i) {
        pxy[i] = Id();
        Emit(body, 79 /*OpVectorShuffle*/, {vec2, pxy[i], pos[i], pos[i], 0, 1});
    }
    for (int i = 0; i < 3; ++i) {
        const uint32_t e = Id();
        Emit(body, spv::OpFOrdEqual, {bvec2, e, pxy[i], pxy[(i + 1) % 3]});
        eqx[i] = Id();
        eqy[i] = Id();
        Emit(body, spv::OpCompositeExtract, {Bool(), eqx[i], e, 0});
        Emit(body, spv::OpCompositeExtract, {Bool(), eqy[i], e, 1});
    }
    uint32_t edge[3];
    for (int i = 0; i < 3; ++i) {
        const int j = (i + 2) % 3;
        const uint32_t a = Id();
        edge[i] = Id();
        Emit(body, spv::OpLogicalAnd, {Bool(), a, eqx[i], eqy[j]});
        const uint32_t b2 = Id();
        Emit(body, spv::OpLogicalAnd, {Bool(), b2, eqy[i], eqx[j]});
        Emit(body, spv::OpLogicalOr, {Bool(), edge[i], a, b2});
    }
    // the corner: vertex 1 if it is one, else vertex 2, else vertex 0
    const uint32_t s2 = Id(), ci = Id();
    Emit(body, spv::OpSelect, {i32, s2, edge[2], c2, c0});
    Emit(body, spv::OpSelect, {i32, ci, edge[1], c1, s2});
    // the sign of each vertex in the 4th vertex: -1 at the corner, +1 elsewhere
    uint32_t sign[3];
    for (int i = 0; i < 3; ++i) {
        const uint32_t is = Id();
        sign[i] = Id();
        const uint32_t ic = i == 0 ? c0 : i == 1 ? c1 : c2;
        // IEqual = 170
        Emit(body, 170, {Bool(), is, ci, ic});
        Emit(body, spv::OpSelect, {f32, sign[i], is, fmone, fone});
    }
    auto extend = [&](uint32_t type, uint32_t ncomp, uint32_t v0, uint32_t v1, uint32_t v2) {
        uint32_t t[3];
        const uint32_t vv[3] = {v0, v1, v2};
        for (int i = 0; i < 3; ++i) {
            t[i] = Id();
            if (ncomp == 1) Emit(body, spv::OpFMul, {type, t[i], vv[i], sign[i]});
            else Emit(body, spv::OpVectorTimesScalar, {type, t[i], vv[i], sign[i]});
        }
        const uint32_t s = Id(), r = Id();
        Emit(body, spv::OpFAdd, {type, s, t[0], t[1]});
        Emit(body, spv::OpFAdd, {type, r, s, t[2]});
        return r;
    };
    const uint32_t pos3 = extend(vec4, 4, pos[0], pos[1], pos[2]);
    uint32_t attr3[64];
    if (attrs.size() > 64) { *why = "too many vertex shader outputs"; return false; }
    std::vector<uint32_t> av[3];
    for (size_t k = 0; k < attrs.size(); ++k) {
        const Attr& a = attrs[k];
        uint32_t v[3];
        for (int i = 0; i < 3; ++i) {
            const uint32_t p = Id(), l = Id();
            Emit(body, spv::OpAccessChain, {Ptr(spv::kInput, a.type), p, a.in_var, i == 0 ? c0 : i == 1 ? c1 : c2});
            Emit(body, spv::OpLoad, {a.type, l, p});
            v[i] = l;
            av[i].push_back(l);
        }
        attr3[k] = a.flat ? v[0] : extend(a.type, a.ncomp, v[0], v[1], v[2]);
    }
    // emits one vertex: position `p`, attribute k from `get(k)`
    auto emit_vertex = [&](uint32_t p, auto get) {
        const uint32_t pp = Id();
        Emit(body, spv::OpAccessChain, {pvec4_out, pp, out_pv, c0});
        Emit(body, spv::OpStore, {pp, p});
        for (size_t k = 0; k < attrs.size(); ++k) Emit(body, spv::OpStore, {attrs[k].out_var, get(k)});
        Emit(body, spv::OpEmitVertex, {});
    };
    // vertices: corner, corner + 1, corner + 2 (mod 3), then the 4th
    for (int k = 0; k < 3; ++k) {
        const uint32_t sum = Id(), ge = Id(), wrap = Id(), idx = Id();
        Emit(body, spv::OpIAdd, {i32, sum, ci, ConstI(k)});
        Emit(body, spv::OpSGreaterThanEqual, {Bool(), ge, sum, c3});
        Emit(body, spv::OpISub, {i32, wrap, sum, c3});
        Emit(body, spv::OpSelect, {i32, idx, ge, wrap, sum});
        const uint32_t p = load_pos(idx);
        std::vector<uint32_t> vals;
        for (size_t a = 0; a < attrs.size(); ++a) {
            const uint32_t ap = Id(), al = Id();
            Emit(body, spv::OpAccessChain, {Ptr(spv::kInput, attrs[a].type), ap, attrs[a].in_var, idx});
            Emit(body, spv::OpLoad, {attrs[a].type, al, ap});
            vals.push_back(attrs[a].flat ? av[0][a] : al);
        }
        emit_vertex(p, [&](size_t a) { return vals[a]; });
    }
    emit_vertex(pos3, [&](size_t a) { return attr3[a]; });
    Emit(body, spv::OpEndPrimitive, {});
    Emit(body, spv::OpReturn, {});
    Emit(body, spv::OpFunctionEnd, {});

    // ---- assemble
    std::vector<uint32_t> m{0x07230203u, 0x00010000u, 0, 0, 0};
    Emit(m, spv::OpCapability, {1 /*Shader*/});
    Emit(m, spv::OpCapability, {2 /*Geometry*/});
    Emit(m, spv::OpMemoryModel, {0 /*Logical*/, 1 /*GLSL450*/});
    {
        std::vector<uint32_t> ep{3 /*Geometry*/, main_fn, 0x6E69616Du /*"main"*/, 0};
        ep.insert(ep.end(), ifaces.begin(), ifaces.end());
        EmitV(m, spv::OpEntryPoint, ep);
    }
    Emit(m, spv::OpExecutionMode, {main_fn, 22 /*Triangles (input)*/});
    Emit(m, spv::OpExecutionMode, {main_fn, 29 /*OutputTriangleStrip*/});
    Emit(m, spv::OpExecutionMode, {main_fn, 26 /*OutputVertices*/, 4});
    Emit(m, spv::OpExecutionMode, {main_fn, 0 /*Invocations*/, 1});
    m.insert(m.end(), annot.begin(), annot.end());
    m.insert(m.end(), types_.begin(), types_.end());
    m.insert(m.end(), globals.begin(), globals.end());
    m.insert(m.end(), body.begin(), body.end());
    m[3] = next_;
    *out = std::move(m);
    return true;
}

} // namespace ps4rect
