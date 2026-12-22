// Xenos shader microcode to GLSL (see gpu_shader.h). Instruction semantics follow Xenia's shader interpreter and SPIR-V
// translator (BSD 3-clause, third_party/xenia/LICENSE). GPL v3, see ../../LICENSE.
#include "gpu_shader.h"

#include <cmath>
#include <cstdarg>
#include <cstdio>
#include <cstring>
#include <set>

#include "xenia/gpu/shader_translator.h"
#include "xenia/gpu/ucode.h"

namespace tov::gpu {
namespace {

using namespace xe::gpu;
using namespace xe::gpu::ucode;
using xe::gpu::xenos::ShaderType;

const char* kPreamble = R"GLSL(#version 450
layout(std140, set = 0, binding = 0) uniform XeConstants {
    vec4 fconst[512];
    uvec4 bconst[2];
    uvec4 lconst[8];
    vec4 ndc_scale;
    vec4 ndc_offset;
    uvec4 sys_flags;
    vec4 sys_alpha_ref;
    uvec4 vfetch[96];
};
layout(std430, set = 0, binding = 1) readonly buffer XeVertexMemory { uint vmem[]; };

float xe_mul(float a, float b) { return (a == 0.0 || b == 0.0) ? 0.0 : a * b; }
vec4 xe_mul(vec4 a, vec4 b) { return vec4(xe_mul(a.x, b.x), xe_mul(a.y, b.y), xe_mul(a.z, b.z), xe_mul(a.w, b.w)); }
float xe_sat(float v) { return clamp(v, 0.0, 1.0); }
float xe_ge(float a, float b) { return a >= b ? 1.0 : 0.0; }
float xe_max(float a, float b) { return a >= b ? a : b; }
float xe_min(float a, float b) { return a < b ? a : b; }
float xe_rcp(float a) { return 1.0 / a; }
float xe_rcpc(float a) { float r = 1.0 / a; return isinf(r) ? (r < 0.0 ? -3.4028235e38 : 3.4028235e38) : r; }
float xe_rcpf(float a) { float r = 1.0 / a; return isinf(r) ? 0.0 : r; }
float xe_rsq(float a) { return inversesqrt(a); }
float xe_rsqc(float a) { float r = inversesqrt(a); return isinf(r) ? (r < 0.0 ? -3.4028235e38 : 3.4028235e38) : r; }
float xe_rsqf(float a) { float r = inversesqrt(a); return isinf(r) ? 0.0 : r; }

uint xe_vw(uint fc, uint addr) {
    uvec4 v = vfetch[fc];
    if (addr < v.x || addr - v.x >= v.y) return 0u;
    return vmem[v.z + (addr - v.x)];
}
float xe_half(uint h) { return unpackHalf2x16(h & 0xFFFFu).x; }
float xe_snorm(float v, float m, bool nozero) { return nozero ? (v + 0.5) / (m + 0.5) : max(v / m, -1.0); }
int xe_sext(uint v, int bits) { return bitfieldExtract(int(v), 0, bits); }
)GLSL";

std::string Fmt(const char* f, ...) {
    char buf[1024];
    va_list args;
    va_start(args, f);
    vsnprintf(buf, sizeof(buf), f, args);
    va_end(args);
    return buf;
}

const char* kComp = "xyzw";

class GlslTranslator final : public ShaderTranslator {
public:
    std::vector<TranslatedShader::Sampler> samplers;

protected:
    void Reset() override {
        ShaderTranslator::Reset();
        body_.clear();
        samplers.clear();
        sampler_seen_.clear();
        last_vfetch_fc_ = 0;
        exec_open_ = false;
        indent_ = 1;
    }

    void StartTranslation() override {
        const bool vs = is_vertex_shader();
        auto& sh = current_shader();
        // Registers and state.
        Line("vec4 r[%u];", std::max(register_count(), 1u));
        Line("int a0 = 0; int aL = 0; bool p0 = false; float ps = 0.0;");
        Line("int cstack[16]; int csp = 0; uint lcount[4]; int laddr[4]; int lsp = 0;");
        Line("for (int i = 0; i < %u; ++i) r[i] = vec4(0.0);", std::max(register_count(), 1u));
        if (vs) {
            Line("r[0].x = float(gl_VertexIndex);");
        } else {
            Line("for (int i = 0; i < %u && i < 16; ++i) r[i] = vi[i];", std::max(register_count(), 1u));
            // Pixel position (SQ_PROGRAM_CNTL.param_gen) in screen pixels: tile-local position minus the window offset.
            // sys_flags.x bit 9 enables it and bits 16..23 give the register; y, z hold the window offset, w the samples per pixel.
            Line("if ((sys_flags.x & 0x200u) != 0u) {");
            Line("  uint pgi = (sys_flags.x >> 16) & 0xFFu;");
            Line("  if (pgi < %uu) r[pgi] = vec4(floor(gl_FragCoord.xy / vec2(float(sys_flags.w & 0xFFu), float(sys_flags.w >> 8))) - vec2(float(int(sys_flags.y)), float(int(sys_flags.z))), 0.0, 0.0);",
                 std::max(register_count(), 1u));
            Line("}");
        }
        Line("int pc = 0;");
        Line("for (int guard = 0; guard < 4096; ++guard) {");
        Line("switch (pc) {");
        (void)sh;
    }

    void ProcessLabel(uint32_t) override {}

    void ProcessControlFlowInstructionBegin(uint32_t cf_index) override {
        cur_cf_ = cf_index;
        Line("case %u: {", cf_index);
        ++indent_;
    }
    void ProcessControlFlowInstructionEnd(uint32_t) override {
        --indent_;
        Line("}");
    }

    void ProcessExecInstructionBegin(const ParsedExecInstruction& instr) override {
        exec_open_ = false;
        switch (instr.type) {
            case ParsedExecInstruction::Type::kConditional:
                Line("if (((bconst[%u][%u] >> %u) & 1u) %s 0u) {", instr.bool_constant_index >> 7,
                     (instr.bool_constant_index >> 5) & 3, instr.bool_constant_index & 31, instr.condition ? "!=" : "==");
                exec_open_ = true;
                ++indent_;
                break;
            case ParsedExecInstruction::Type::kPredicated:
                Line("if (p0 == %s) {", instr.condition ? "true" : "false");
                exec_open_ = true;
                ++indent_;
                break;
            default:
                break;
        }
    }
    void ProcessExecInstructionEnd(const ParsedExecInstruction& instr) override {
        if (exec_open_) {
            --indent_;
            Line("}");
            exec_open_ = false;
        }
        if (instr.is_end) Line("return;");
    }

    void ProcessLoopStartInstruction(const ParsedLoopStartInstruction& instr) override {
        const uint32_t c = instr.loop_constant_index;
        Line("{ uint lc = lconst[%u][%u];", c >> 2, c & 3);
        Line("  lcount[3] = lcount[2]; lcount[2] = lcount[1]; lcount[1] = lcount[0]; lcount[0] = lc & 0xFFu;");
        Line("  laddr[3] = laddr[2]; laddr[2] = laddr[1]; laddr[1] = laddr[0]; laddr[0] = aL;");
        if (!instr.is_repeat) Line("  aL = int((lc >> 8) & 0xFFu);");
        Line("  if (lcount[0] == 0u) { aL = laddr[0]; laddr[0] = laddr[1]; laddr[1] = laddr[2]; laddr[2] = laddr[3];");
        Line("    lcount[0] = lcount[1]; lcount[1] = lcount[2]; lcount[2] = lcount[3]; pc = %u; continue; }", instr.loop_skip_address);
        Line("}");
    }
    void ProcessLoopEndInstruction(const ParsedLoopEndInstruction& instr) override {
        const uint32_t c = instr.loop_constant_index;
        Line("{ uint cnt = lcount[0] - 1u; lcount[0] = cnt;");
        std::string brk = "cnt == 0u";
        if (instr.is_predicated_break) brk += Fmt(" %s (p0 == %s)", instr.predicate_condition ? "||" : "&&", "true");
        if (instr.is_predicated_break && !instr.predicate_condition) brk = "cnt == 0u || p0 == false";
        Line("  if (!(%s)) { aL += bitfieldExtract(int(lconst[%u][%u]), 16, 8); pc = %u; continue; }", brk.c_str(), c >> 2, c & 3,
             instr.loop_body_address);
        Line("  aL = laddr[0]; laddr[0] = laddr[1]; laddr[1] = laddr[2]; laddr[2] = laddr[3];");
        Line("  lcount[0] = lcount[1]; lcount[1] = lcount[2]; lcount[2] = lcount[3];");
        Line("}");
    }
    void ProcessCallInstruction(const ParsedCallInstruction& instr) override {
        std::string cond = "true";
        if (instr.type == ParsedCallInstruction::Type::kConditional)
            cond = Fmt("((bconst[%u][%u] >> %u) & 1u) %s 0u", instr.bool_constant_index >> 7, (instr.bool_constant_index >> 5) & 3,
                       instr.bool_constant_index & 31, instr.condition ? "!=" : "==");
        else if (instr.type == ParsedCallInstruction::Type::kPredicated)
            cond = instr.condition ? "p0" : "!p0";
        Line("if (%s && csp < 16) { cstack[csp++] = %u; pc = %u; continue; }", cond.c_str(), cur_cf_ + 1,
             instr.target_address);
    }
    void ProcessReturnInstruction(const ParsedReturnInstruction&) override {
        Line("if (csp > 0) { pc = cstack[--csp]; continue; } else { return; }");
    }
    void ProcessJumpInstruction(const ParsedJumpInstruction& instr) override {
        std::string cond = "true";
        if (instr.type == ParsedJumpInstruction::Type::kConditional)
            cond = Fmt("((bconst[%u][%u] >> %u) & 1u) %s 0u", instr.bool_constant_index >> 7, (instr.bool_constant_index >> 5) & 3,
                       instr.bool_constant_index & 31, instr.condition ? "!=" : "==");
        else if (instr.type == ParsedJumpInstruction::Type::kPredicated)
            cond = instr.condition ? "p0" : "!p0";
        Line("if (%s) { pc = %u; continue; }", cond.c_str(), instr.target_address);
    }
    void ProcessAllocInstruction(const ParsedAllocInstruction&, uint8_t) override {}

    // ---- fetch ---------------------------------------------------------------------------------------------------
    void ProcessVertexFetchInstruction(const ParsedVertexFetchInstruction& instr) override {
        Line("{");
        ++indent_;
        if (instr.is_predicated) Line("if (p0 == %s) {", instr.predicate_condition ? "true" : "false");
        const auto& a = instr.attributes;
        if (!instr.is_mini_fetch) {
            // Fetch constant index lives in the operand (kVertexFetchConstant), the index in operand 0.
            last_vfetch_fc_ = instr.operands[1].storage_index;
            last_vfetch_stride_ = a.stride;
            Line("vf_fc = %uu;", last_vfetch_fc_);
            Line("vf_addr = uint(floor(%s + %s)) * %uu + vfetch[%uu].x;", Operand(instr.operands[0], false).c_str(),
                 a.is_index_rounded ? "0.5" : "0.0", a.stride, last_vfetch_fc_);
        }
        Line("{ uint d0 = xe_vw(vf_fc, uint(int(vf_addr) + %d)); uint d1 = xe_vw(vf_fc, uint(int(vf_addr) + %d + 1)); "
             "uint d2 = xe_vw(vf_fc, uint(int(vf_addr) + %d + 2)); uint d3 = xe_vw(vf_fc, uint(int(vf_addr) + %d + 3));",
             a.offset, a.offset, a.offset, a.offset);
        Line("  vec4 vfr = vec4(0.0);");
        EmitVertexDecode(a);
        WriteVec(instr.result, "vfr");
        Line("}");
        if (instr.is_predicated) Line("}");
        --indent_;
        Line("}");
    }

    void EmitVertexDecode(const ParsedVertexFetchInstruction::Attributes& a) {
        const bool sgn = a.is_signed, norm = !a.is_integer;
        const bool nozero = a.signed_rf_mode == xenos::SignedRepeatingFractionMode::kNoZero;
        auto packed = [&](const char* word, int n, const int* widths, const int* offsets) {
            for (int i = 0; i < n; ++i) {
                const int w = widths[i], o = offsets[i];
                if (sgn) {
                    if (norm)
                        Line("  vfr.%c = xe_snorm(float(xe_sext(%s >> %d, %d)), %d.0, %s);", kComp[i], word, o, w,
                             (1 << (w - 1)) - 1, nozero ? "true" : "false");
                    else
                        Line("  vfr.%c = float(xe_sext(%s >> %d, %d));", kComp[i], word, o, w);
                } else {
                    if (norm)
                        Line("  vfr.%c = float((%s >> %d) & %uu) / %u.0;", kComp[i], word, o, (1u << w) - 1, (1u << w) - 1);
                    else
                        Line("  vfr.%c = float((%s >> %d) & %uu);", kComp[i], word, o, (1u << w) - 1);
                }
            }
        };
        using VF = xenos::VertexFormat;
        switch (a.data_format) {
            case VF::k_8_8_8_8: {
                int w[4] = {8, 8, 8, 8}, o[4] = {0, 8, 16, 24};
                packed("d0", 4, w, o);
            } break;
            case VF::k_2_10_10_10: {
                int w[4] = {10, 10, 10, 2}, o[4] = {0, 10, 20, 30};
                packed("d0", 4, w, o);
            } break;
            case VF::k_10_11_11: {
                int w[3] = {11, 11, 10}, o[3] = {0, 11, 22};
                packed("d0", 3, w, o);
            } break;
            case VF::k_11_11_10: {
                int w[3] = {10, 11, 11}, o[3] = {0, 10, 21};
                packed("d0", 3, w, o);
            } break;
            case VF::k_16_16: {
                int w[2] = {16, 16}, o[2] = {0, 16};
                packed("d0", 2, w, o);
            } break;
            case VF::k_16_16_16_16: {
                int w[2] = {16, 16}, o[2] = {0, 16};
                packed("d0", 2, w, o);
                // z, w from d1
                for (int i = 0; i < 2; ++i) {
                    if (sgn) {
                        if (norm)
                            Line("  vfr.%c = xe_snorm(float(xe_sext(d1 >> %d, 16)), 32767.0, %s);", kComp[2 + i], o[i],
                                 nozero ? "true" : "false");
                        else
                            Line("  vfr.%c = float(xe_sext(d1 >> %d, 16));", kComp[2 + i], o[i]);
                    } else {
                        Line("  vfr.%c = float((d1 >> %d) & 0xFFFFu)%s;", kComp[2 + i], o[i], norm ? " / 65535.0" : "");
                    }
                }
            } break;
            case VF::k_16_16_FLOAT:
                Line("  vfr.x = xe_half(d0); vfr.y = xe_half(d0 >> 16);");
                break;
            case VF::k_16_16_16_16_FLOAT:
                Line("  vfr.x = xe_half(d0); vfr.y = xe_half(d0 >> 16); vfr.z = xe_half(d1); vfr.w = xe_half(d1 >> 16);");
                break;
            case VF::k_32:
            case VF::k_32_32:
            case VF::k_32_32_32_32: {
                const char* d[4] = {"d0", "d1", "d2", "d3"};
                for (int i = 0; i < 4; ++i) {
                    if (sgn) {
                        Line("  vfr.%c = float(int(%s))%s;", kComp[i], d[i], norm ? (nozero ? " / 2147483647.5 + 0.0" : " / 2147483647.0") : "");
                    } else {
                        Line("  vfr.%c = float(%s)%s;", kComp[i], d[i], norm ? " / 4294967295.0" : "");
                    }
                }
            } break;
            case VF::k_32_FLOAT:
                Line("  vfr.x = uintBitsToFloat(d0);");
                break;
            case VF::k_32_32_FLOAT:
                Line("  vfr.xy = vec2(uintBitsToFloat(d0), uintBitsToFloat(d1));");
                break;
            case VF::k_32_32_32_FLOAT:
                Line("  vfr.xyz = vec3(uintBitsToFloat(d0), uintBitsToFloat(d1), uintBitsToFloat(d2));");
                break;
            case VF::k_32_32_32_32_FLOAT:
                Line("  vfr = vec4(uintBitsToFloat(d0), uintBitsToFloat(d1), uintBitsToFloat(d2), uintBitsToFloat(d3));");
                break;
            default:
                break;
        }
        if (a.exp_adjust) Line("  vfr *= %s;", Fmt("%.9g", std::exp2(float(a.exp_adjust))).c_str());
    }

    void ProcessTextureFetchInstruction(const ParsedTextureFetchInstruction& instr) override {
        Line("{");
        ++indent_;
        if (instr.is_predicated) Line("if (p0 == %s) {", instr.predicate_condition ? "true" : "false");
        const uint32_t fc = instr.operands[1].storage_index;
        const uint32_t dim = uint32_t(instr.dimension);
        using FO = ucode::FetchOpcode;
        if (instr.opcode == FO::kTextureFetch) {
            Note(fc, dim);
            std::string coord = Operand(instr.operands[0], false);
            std::string call;
            const char* base = dim == 2 ? "tex3d" : (dim == 3 ? "texcube" : "tex2d");
            std::string name = Fmt("%s_%u", base, fc);
            std::string lod = instr.attributes.use_register_lod ? "tfetch_lod" : "";
            std::string uv;
            if (dim == 0)
                uv = Fmt("vec2(%s.x, 0.5)", coord.c_str());
            else if (dim == 1)
                uv = Fmt("%s.xy", coord.c_str());
            else if (dim == 2)
                uv = Fmt("%s.xyz", coord.c_str());
            else
                uv = Fmt("vec3(%s.xy / abs(%s.z) + vec2(0.5), %s.w)", coord.c_str(), coord.c_str(), coord.c_str());
            if (instr.attributes.unnormalized_coordinates) {
                if (dim <= 1) uv = Fmt("(%s) / vec2(textureSize(%s, 0))", uv.c_str(), name.c_str());
                else if (dim == 2) uv = Fmt("(%s) / vec3(textureSize(%s, 0))", uv.c_str(), name.c_str());
            }
            if (dim == 3 && instr.attributes.use_register_lod) uv = uv;
            std::string sample;
            if (is_vertex_shader() || instr.attributes.use_register_lod || !instr.attributes.use_computed_lod)
                sample = Fmt("textureLod(%s, %s, %s)", name.c_str(), uv.c_str(),
                             instr.attributes.use_register_lod ? "tfetch_lod" : Fmt("%.9g", instr.attributes.lod_bias).c_str());
            else if (instr.attributes.lod_bias != 0.0f)
                sample = Fmt("texture(%s, %s, %.9g)", name.c_str(), uv.c_str(), instr.attributes.lod_bias);
            else
                sample = Fmt("texture(%s, %s)", name.c_str(), uv.c_str());
            Line("vec4 tfr = %s;", sample.c_str());
            if (instr.has_result()) WriteVec(instr.result, "tfr");
        } else if (instr.opcode == FO::kSetTextureLod) {
            Line("tfetch_lod = (%s).x;", Operand(instr.operands[0], false).c_str());
        } else if (instr.opcode == FO::kGetTextureComputedLod || instr.opcode == FO::kGetTextureBorderColorFrac ||
                   instr.opcode == FO::kGetTextureWeights || instr.opcode == FO::kGetTextureGradients) {
            if (instr.has_result()) WriteVec(instr.result, "vec4(0.0)");
        }
        if (instr.is_predicated) Line("}");
        --indent_;
        Line("}");
    }

    // ---- ALU -----------------------------------------------------------------------------------------------------
    void ProcessAluInstruction(const ParsedAluInstruction& instr, uint8_t) override {
        Line("{");
        ++indent_;
        if (instr.is_predicated) Line("if (p0 == %s) {", instr.predicate_condition ? "true" : "false");
        using VO = AluVectorOpcode;
        using SO = AluScalarOpcode;
        const bool vector_side_effect =
            (instr.vector_opcode >= VO::kSetpEqPush && instr.vector_opcode <= VO::kKillNe) || instr.vector_opcode == VO::kMaxA;
        const bool vector_active = instr.vector_and_constant_result.original_write_mask != 0 || vector_side_effect;
        // Operands are read before anything is written: both halves of an instruction see the old state.
        std::string vo[3];
        for (uint32_t i = 0; i < instr.vector_operand_count; ++i) vo[i] = Operand(instr.vector_operands[i], true);
        std::vector<std::string> sa;
        for (uint32_t i = 0; i < instr.scalar_operand_count; ++i) {
            const auto& op = instr.scalar_operands[i];
            std::string v = Operand(op, true);
            for (uint32_t c = 0; c < op.component_count; ++c) sa.push_back(Fmt("(%s).%c", v.c_str(), kComp[c]));
        }
        if (vector_active) {
            Line("vec4 vres = vec4(0.0);");
            for (uint32_t i = 0; i < instr.vector_operand_count; ++i) Line("vec4 v%u = %s;", i, vo[i].c_str());
            EmitVectorOp(instr.vector_opcode);
        }
        const bool scalar_active = instr.scalar_opcode != SO::kRetainPrev;
        if (scalar_active) {
            for (size_t i = 0; i < sa.size(); ++i) Line("float s%zu = %s;", i, sa[i].c_str());
            Line("float sres = ps;");
            EmitScalarOp(instr.scalar_opcode);
        }
        if (vector_active && instr.vector_and_constant_result.original_write_mask) WriteVec(instr.vector_and_constant_result, "vres");
        if (scalar_active || instr.scalar_result.original_write_mask) {
            if (instr.scalar_result.original_write_mask) {
                std::string v = instr.scalar_result.is_clamped ? "xe_sat(sres)" : "sres";
                WriteScalar(instr.scalar_result, v);
            }
            if (scalar_active) Line("ps = sres;");
        }
        if (instr.is_predicated) Line("}");
        --indent_;
        Line("}");
    }

    void EmitVectorOp(AluVectorOpcode op) {
        using VO = AluVectorOpcode;
        switch (op) {
            case VO::kAdd: Line("vres = v0 + v1;"); break;
            case VO::kMul: Line("vres = xe_mul(v0, v1);"); break;
            case VO::kMax: Line("vres = vec4(xe_max(v0.x,v1.x), xe_max(v0.y,v1.y), xe_max(v0.z,v1.z), xe_max(v0.w,v1.w));"); break;
            case VO::kMin: Line("vres = vec4(xe_min(v0.x,v1.x), xe_min(v0.y,v1.y), xe_min(v0.z,v1.z), xe_min(v0.w,v1.w));"); break;
            case VO::kSeq: Line("vres = vec4(equal(v0, v1));"); break;
            case VO::kSgt: Line("vres = vec4(greaterThan(v0, v1));"); break;
            case VO::kSge: Line("vres = vec4(greaterThanEqual(v0, v1));"); break;
            case VO::kSne: Line("vres = vec4(notEqual(v0, v1));"); break;
            case VO::kFrc: Line("vres = v0 - floor(v0);"); break;
            case VO::kTrunc: Line("vres = trunc(v0);"); break;
            case VO::kFloor: Line("vres = floor(v0);"); break;
            case VO::kMad: Line("vres = xe_mul(v0, v1) + v2;"); break;
            case VO::kCndEq: Line("vres = mix(v2, v1, equal(v0, vec4(0.0)));"); break;
            case VO::kCndGe: Line("vres = mix(v2, v1, greaterThanEqual(v0, vec4(0.0)));"); break;
            case VO::kCndGt: Line("vres = mix(v2, v1, greaterThan(v0, vec4(0.0)));"); break;
            case VO::kDp4: Line("{ vec4 m = xe_mul(v0, v1); vres = vec4(m.x + m.y + m.z + m.w); }"); break;
            case VO::kDp3: Line("{ vec4 m = xe_mul(v0, v1); vres = vec4(m.x + m.y + m.z); }"); break;
            case VO::kDp2Add: Line("{ vec4 m = xe_mul(v0, v1); vres = vec4(m.x + m.y + v2.x); }"); break;
            case VO::kCube:
                Line("{ float x = v0.z, y = v0.w, z = v0.x; float xa = abs(x), ya = abs(y), za = abs(z);");
                Line("  if (za >= xa && za >= ya) { bool n = z < 0.0; vres = vec4(-y, n ? -x : x, z, n ? 5.0 : 4.0); }");
                Line("  else if (ya >= xa) { bool n = y < 0.0; vres = vec4(n ? -z : z, x, y, n ? 3.0 : 2.0); }");
                Line("  else { bool n = x < 0.0; vres = vec4(-y, n ? z : -z, x, n ? 1.0 : 0.0); }");
                Line("  vres.z *= 2.0; }");
                break;
            case VO::kMax4:
                Line("{ float m = (v0.x >= v0.y && v0.x >= v0.z && v0.x >= v0.w) ? v0.x : ((v0.y >= v0.z && v0.y >= v0.w) ? v0.y : "
                     "(v0.z >= v0.w ? v0.z : v0.w)); vres = vec4(m); }");
                break;
            case VO::kSetpEqPush:
                Line("p0 = v0.w == 0.0 && v1.w == 0.0; vres = vec4((v0.x == 0.0 && v1.x == 0.0) ? 0.0 : v0.x + 1.0);");
                break;
            case VO::kSetpNePush:
                Line("p0 = v0.w == 0.0 && v1.w != 0.0; vres = vec4((v0.x == 0.0 && v1.x != 0.0) ? 0.0 : v0.x + 1.0);");
                break;
            case VO::kSetpGtPush:
                Line("p0 = v0.w == 0.0 && v1.w > 0.0; vres = vec4((v0.x == 0.0 && v1.x > 0.0) ? 0.0 : v0.x + 1.0);");
                break;
            case VO::kSetpGePush:
                Line("p0 = v0.w == 0.0 && v1.w >= 0.0; vres = vec4((v0.x == 0.0 && v1.x >= 0.0) ? 0.0 : v0.x + 1.0);");
                break;
            case VO::kKillEq: Line("vres = vec4(any(equal(v0, v1))); if (vres.x != 0.0) { KILL }"); break;
            case VO::kKillGt: Line("vres = vec4(any(greaterThan(v0, v1))); if (vres.x != 0.0) { KILL }"); break;
            case VO::kKillGe: Line("vres = vec4(any(greaterThanEqual(v0, v1))); if (vres.x != 0.0) { KILL }"); break;
            case VO::kKillNe: Line("vres = vec4(any(notEqual(v0, v1))); if (vres.x != 0.0) { KILL }"); break;
            case VO::kDst:
                Line("vres = vec4(1.0, xe_mul(v0.y, v1.y), v0.z, v1.w);");
                break;
            case VO::kMaxA:
                Line("a0 = int(floor(clamp(v0.w, -256.0, 255.0) + 0.5));");
                Line("vres = vec4(xe_max(v0.x,v1.x), xe_max(v0.y,v1.y), xe_max(v0.z,v1.z), xe_max(v0.w,v1.w));");
                break;
            default: break;
        }
    }

    void EmitScalarOp(AluScalarOpcode op) {
        using SO = AluScalarOpcode;
        switch (op) {
            case SO::kAdds: case SO::kAddsc0: case SO::kAddsc1: Line("sres = s0 + s1;"); break;
            case SO::kAddsPrev: Line("sres = s0 + ps;"); break;
            case SO::kMuls: case SO::kMulsc0: case SO::kMulsc1: Line("sres = xe_mul(s0, s1);"); break;
            case SO::kMulsPrev: Line("sres = xe_mul(s0, ps);"); break;
            case SO::kMulsPrev2:
                Line("sres = (ps == -3.4028235e38 || isinf(ps) || isinf(s1) || s1 <= 0.0) ? -3.4028235e38 : xe_mul(s0, ps);");
                break;
            case SO::kMaxs: Line("sres = xe_max(s0, s1);"); break;
            case SO::kMins: Line("sres = xe_min(s0, s1);"); break;
            case SO::kSeqs: Line("sres = float(s0 == 0.0);"); break;
            case SO::kSgts: Line("sres = float(s0 > 0.0);"); break;
            case SO::kSges: Line("sres = float(s0 >= 0.0);"); break;
            case SO::kSnes: Line("sres = float(s0 != 0.0);"); break;
            case SO::kFrcs: Line("sres = s0 - floor(s0);"); break;
            case SO::kTruncs: Line("sres = trunc(s0);"); break;
            case SO::kFloors: Line("sres = floor(s0);"); break;
            case SO::kExp: Line("sres = exp2(s0);"); break;
            case SO::kLogc: Line("sres = log2(s0); if (isinf(sres) && sres < 0.0) sres = -3.4028235e38;"); break;
            case SO::kLog: Line("sres = log2(s0);"); break;
            case SO::kRcpc: Line("sres = xe_rcpc(s0);"); break;
            case SO::kRcpf: Line("sres = xe_rcpf(s0);"); break;
            case SO::kRcp: Line("sres = xe_rcp(s0);"); break;
            case SO::kRsqc: Line("sres = xe_rsqc(s0);"); break;
            case SO::kRsqf: Line("sres = xe_rsqf(s0);"); break;
            case SO::kRsq: Line("sres = xe_rsq(s0);"); break;
            case SO::kMaxAs:
                Line("a0 = int(floor(clamp(s0, -256.0, 255.0) + 0.5)); sres = xe_max(s0, s1);");
                break;
            case SO::kMaxAsf:
                Line("a0 = int(floor(clamp(s0, -256.0, 255.0))); sres = xe_max(s0, s1);");
                break;
            case SO::kSubs: case SO::kSubsc0: case SO::kSubsc1: Line("sres = s0 - s1;"); break;
            case SO::kSubsPrev: Line("sres = s0 - ps;"); break;
            case SO::kSetpEq: Line("p0 = s0 == 0.0; sres = float(!p0);"); break;
            case SO::kSetpNe: Line("p0 = s0 != 0.0; sres = float(!p0);"); break;
            case SO::kSetpGt: Line("p0 = s0 > 0.0; sres = float(!p0);"); break;
            case SO::kSetpGe: Line("p0 = s0 >= 0.0; sres = float(!p0);"); break;
            case SO::kSetpInv: Line("p0 = s0 == 1.0; sres = p0 ? 0.0 : (s0 == 0.0 ? 1.0 : s0);"); break;
            case SO::kSetpPop: Line("{ float n = s0 - 1.0; p0 = n <= 0.0; sres = p0 ? 0.0 : n; }"); break;
            case SO::kSetpClr: Line("p0 = false; sres = 3.4028235e38;"); break;
            case SO::kSetpRstr: Line("p0 = s0 == 0.0; sres = p0 ? 0.0 : s0;"); break;
            case SO::kKillsEq: Line("sres = float(s0 == 0.0); if (sres != 0.0) { KILL }"); break;
            case SO::kKillsGt: Line("sres = float(s0 > 0.0); if (sres != 0.0) { KILL }"); break;
            case SO::kKillsGe: Line("sres = float(s0 >= 0.0); if (sres != 0.0) { KILL }"); break;
            case SO::kKillsNe: Line("sres = float(s0 != 0.0); if (sres != 0.0) { KILL }"); break;
            case SO::kKillsOne: Line("sres = float(s0 == 1.0); if (sres != 0.0) { KILL }"); break;
            case SO::kSqrt: Line("sres = sqrt(s0);"); break;
            case SO::kSin: Line("sres = sin(s0);"); break;
            case SO::kCos: Line("sres = cos(s0);"); break;
            default: break;
        }
    }

    // ---- operands and results ------------------------------------------------------------------------------------
    // Returns a vec4 expression for an operand; `pad` replicates the last swizzled component up to four.
    std::string Operand(const InstructionOperand& op, bool apply_modifiers) {
        std::string base;
        std::string idx;
        switch (op.storage_addressing_mode) {
            case InstructionStorageAddressingMode::kAddressRegisterRelative: idx = Fmt("%u + a0", op.storage_index); break;
            case InstructionStorageAddressingMode::kLoopRelative: idx = Fmt("%u + aL", op.storage_index); break;
            default: break;
        }
        switch (op.storage_source) {
            case InstructionStorageSource::kRegister:
                if (idx.empty()) base = Fmt("r[%u]", op.storage_index);
                else base = Fmt("r[clamp(%s, 0, %d)]", idx.c_str(), int(std::max(register_count(), 1u)) - 1);
                break;
            case InstructionStorageSource::kConstantFloat: {
                const uint32_t off = is_pixel_shader() ? kFloatConstantsPerStage : 0;
                if (idx.empty()) base = Fmt("fconst[%u]", off + op.storage_index);
                else base = Fmt("fconst[%u + clamp(%s, 0, 255)]", off, idx.c_str());
            } break;
            default:
                base = "vec4(0.0)";
                break;
        }
        std::string sw;
        for (uint32_t i = 0; i < 4; ++i) {
            SwizzleSource s = op.GetComponent(i);
            sw += (s <= SwizzleSource::kW) ? kComp[uint32_t(s)] : 'x';
        }
        std::string e = base + "." + sw;
        if (apply_modifiers) {
            if (op.is_absolute_value) e = "abs(" + e + ")";
            if (op.is_negated) e = "-(" + e + ")";
        }
        return e;
    }

    std::string DestRef(const InstructionResult& r) {
        std::string idx;
        switch (r.storage_addressing_mode) {
            case InstructionStorageAddressingMode::kAddressRegisterRelative: idx = Fmt("%u + a0", r.storage_index); break;
            case InstructionStorageAddressingMode::kLoopRelative: idx = Fmt("%u + aL", r.storage_index); break;
            default: break;
        }
        switch (r.storage_target) {
            case InstructionStorageTarget::kRegister:
                return idx.empty() ? Fmt("r[%u]", r.storage_index) : Fmt("r[clamp(%s, 0, %d)]", idx.c_str(), int(std::max(register_count(), 1u)) - 1);
            case InstructionStorageTarget::kInterpolator: return Fmt("o_i[%u]", r.storage_index);
            case InstructionStorageTarget::kPosition: return "o_pos";
            case InstructionStorageTarget::kPointSizeEdgeFlagKillVertex: return "o_misc";
            case InstructionStorageTarget::kColor: return Fmt("o_c[%u]", r.storage_index);
            case InstructionStorageTarget::kDepth: return "o_depth";
            default: return "";
        }
    }

    void WriteComponent(const InstructionResult& r, uint32_t i, const std::string& value, const std::string& dest) {
        (void)r;
        // dest is a vec4 expression for every target except depth (float).
        if (r.storage_target == InstructionStorageTarget::kDepth) Line("%s = %s;", dest.c_str(), value.c_str());
        else if (r.storage_target == InstructionStorageTarget::kPointSizeEdgeFlagKillVertex && i == 3) return;
        else Line("%s.%c = %s;", dest.c_str(), kComp[i], value.c_str());
    }

    void WriteVec(const InstructionResult& r, const std::string& vec) {
        const std::string dest = DestRef(r);
        if (dest.empty()) return;
        const uint32_t mask = r.GetUsedWriteMask();
        for (uint32_t i = 0; i < 4; ++i) {
            if (!(mask & (1u << i))) continue;
            std::string v;
            switch (r.components[i]) {
                case SwizzleSource::k0: v = "0.0"; break;
                case SwizzleSource::k1: v = "1.0"; break;
                default: v = Fmt("%s.%c", vec.c_str(), kComp[uint32_t(r.components[i])]); break;
            }
            if (r.is_clamped) v = "xe_sat(" + v + ")";
            WriteComponent(r, i, v, dest);
        }
    }
    void WriteScalar(const InstructionResult& r, const std::string& value) {
        const std::string dest = DestRef(r);
        if (dest.empty()) return;
        const uint32_t mask = r.GetUsedWriteMask();
        for (uint32_t i = 0; i < 4; ++i)
            if (mask & (1u << i)) WriteComponent(r, i, value, dest);
    }

    std::vector<uint8_t> CompleteTranslation() override {
        // Close switch and guard loop.
        Line("}");  // switch
        Line("break;");
        Line("}");  // for
        std::string src = Assemble();
        return std::vector<uint8_t>(src.begin(), src.end());
    }

    void Note(uint32_t fc, uint32_t dim) {
        const uint64_t key = (uint64_t(fc) << 8) | dim;
        if (sampler_seen_.insert(key).second) samplers.push_back({fc, dim});
    }

private:
    void Line(const char* f, ...) __attribute__((format(printf, 2, 3))) {
        char buf[2048];
        va_list args;
        va_start(args, f);
        vsnprintf(buf, sizeof(buf), f, args);
        va_end(args);
        body_.append(std::string(indent_ * 2, ' '));
        body_ += buf;
        body_ += '\n';
    }

    std::string Assemble() {
        const bool vs = is_vertex_shader();
        std::string s = kPreamble;
        if (vs) {
            for (int i = 0; i < 16; ++i) s += Fmt("layout(location = %d) out vec4 vo%d;\n", i, i);
            s += "vec4 o_pos = vec4(0.0, 0.0, 0.0, 1.0);\nvec4 o_i[16];\nvec4 o_misc = vec4(0.0);\n";
        } else {
            for (int i = 0; i < 16; ++i) s += Fmt("layout(location = %d) in vec4 vin%d;\n", i, i);
            s += "vec4 vi[16];\n";
            s += "layout(location = 0) out vec4 oc[4];\n";
            s += "vec4 o_c[4];\nfloat o_depth = 0.0;\n";
        }
        for (const auto& sm : samplers) {
            const char* type = sm.dimension == 2 ? "sampler3D" : (sm.dimension == 3 ? "sampler2DArray" : "sampler2D");
            const char* base = sm.dimension == 2 ? "tex3d" : (sm.dimension == 3 ? "texcube" : "tex2d");
            const uint32_t binding = (sm.dimension == 2 ? kSamplerBinding3D : (sm.dimension == 3 ? kSamplerBindingCube : kSamplerBinding2D)) + sm.fetch_constant;
            s += Fmt("layout(set = 1, binding = %u) uniform %s %s_%u;\n", binding, type, base, sm.fetch_constant);
        }
        if (vs) s += "int xe_dummy_vs;\n";
        s += "void xe_main() {\n";
        s += "  float tfetch_lod = 0.0;\n";
        if (vs) s += "  uint vf_fc = 0u; uint vf_addr = 0u;\n";
        std::string body = body_;
        // KILL placeholder.
        const std::string kill = vs ? "" : "discard;";
        for (size_t pos = 0; (pos = body.find("KILL", pos)) != std::string::npos;) {
            body.replace(pos, 4, kill);
            pos += kill.size();
        }
        s += body;
        s += "}\n";
        s += "void main() {\n";
        if (vs) {
            s += "  for (int i = 0; i < 16; ++i) o_i[i] = vec4(0.0);\n";
            s += "  xe_main();\n";
            for (int i = 0; i < 16; ++i) s += Fmt("  vo%d = o_i[%d];\n", i, i);
            s += "  gl_Position = vec4(o_pos.xyz * ndc_scale.xyz + ndc_offset.xyz * o_pos.w, o_pos.w);\n";
            s += "  gl_PointSize = o_misc.x > 0.0 ? o_misc.x : 1.0;\n";
        } else {
            s += "  for (int i = 0; i < 4; ++i) o_c[i] = vec4(0.0);\n";
            for (int i = 0; i < 16; ++i) s += Fmt("  vi[%d] = vin%d;\n", i, i);
            s += "  xe_main();\n";
            s += "  uint af = sys_flags.x & 0xFFu;\n";
            s += "  if ((sys_flags.x & 0x100u) != 0u) {\n";
            s += "    float a = o_c[0].a, ref = sys_alpha_ref.x; bool pass = true;\n";
            s += "    if (af == 0u) pass = false; else if (af == 1u) pass = a < ref; else if (af == 2u) pass = a == ref;\n";
            s += "    else if (af == 3u) pass = a <= ref; else if (af == 4u) pass = a > ref; else if (af == 5u) pass = a != ref;\n";
            s += "    else if (af == 6u) pass = a >= ref;\n";
            s += "    if (!pass) discard;\n";
            s += "  }\n";
            s += "  for (int i = 0; i < 4; ++i) oc[i] = o_c[i];\n";
            if (current_shader().writes_depth()) s += "  gl_FragDepth = o_depth;\n";
        }
        s += "}\n";
        return s;
    }

    std::string body_;
    std::set<uint64_t> sampler_seen_;
    uint32_t last_vfetch_fc_ = 0, last_vfetch_stride_ = 0;
    bool exec_open_ = false;
    int indent_ = 1;
    uint32_t cur_cf_ = 0;
};

}  // namespace

std::unique_ptr<TranslatedShader> TranslateShader(uint32_t type, const uint32_t* ucode, uint32_t dword_count) {
    auto out = std::make_unique<TranslatedShader>();
    uint64_t h = 1469598103934665603ull;
    for (uint32_t i = 0; i < dword_count; ++i) h = (h ^ ucode[i]) * 1099511628211ull;
    out->hash = h;
    out->shader = std::make_unique<GlslShader>(type ? ShaderType::kPixel : ShaderType::kVertex, h, ucode, dword_count);
    xe::StringBuffer disasm;
    out->shader->AnalyzeUcode(disasm);
    out->disassembly = disasm.to_string();
    GlslTranslator translator;
    auto* translation = out->shader->GetOrCreateTranslation(0);
    if (!translator.TranslateAnalyzedShader(*translation) || !translation->is_valid()) return nullptr;
    out->glsl.assign(translation->translated_binary().begin(), translation->translated_binary().end());
    out->samplers = translator.samplers;
    return out;
}

}  // namespace tov::gpu
