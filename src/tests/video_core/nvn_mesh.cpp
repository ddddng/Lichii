// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <bit>
#include <vector>
#include "shader_recompiler/backend/spirv/emit_spirv.h"
#include "shader_recompiler/frontend/ir/ir_emitter.h"
#include "nvn_mesh.h"
#include "video_core/renderer_vulkan/vk_nvn_direct_reset.h"

extern "C" void prepare_reset_program(uint8_t* code) {
    const auto& program = VideoCommon::NativeIndirectReset::Program;
    std::memcpy(code + 0x80, program.data(), sizeof(program));
}

extern "C" int emit_reset(const nvn_direct_shader_source* source, nvn_direct_shader* shader) {
    return Vulkan::TranslateIndirectReset(*source, *shader);
}

static constexpr Shader::IR::Attribute PrimitiveLines[]{
    Shader::IR::Attribute::Generic0X, Shader::IR::Attribute::Generic1X,
    Shader::IR::Attribute::Generic3X, Shader::IR::Attribute::Generic3Y};

extern "C" void emit_primitive_pixel(nvn_direct_shader* shader,
                                     const nvn_direct_shader_source* source) {
    using namespace Shader;
    ObjectPool<IR::Inst> pool;
    IR::Block block{pool};
    IR::Program program;
    program.stage = Stage::Fragment;
    program.blocks = {&block};
    program.post_order_blocks = {&block};
    program.syntax_list = {{{.block = &block}, IR::AbstractSyntaxNode::Type::Block},
                           {{}, IR::AbstractSyntaxNode::Type::Return}};
    program.info.stores_frag_color[0] = true;
    IR::IREmitter ir{block};
    ir.Prologue();
    for (u32 i = 0; i < 4; ++i) {
        program.info.loads.Set(PrimitiveLines[i], true);
        ir.SetFragColor(0, i, ir.GetAttribute(PrimitiveLines[i]));
    }
    ir.Epilogue();
    Profile profile;
    profile.supported_spirv = 0x00010500;
    RuntimeInfo runtime;
    runtime.previous_stage_stores.mask.set();
    runtime.per_primitive_generics = source->per_primitive_inputs;
    runtime.per_primitive_flat = source->mesh_emulation != 0;
    Backend::Bindings bindings;
    static auto code = Backend::SPIRV::EmitSPIRV(profile, runtime, program, bindings);
    shader->spirv = code.data();
    shader->spirv_words = code.size();
    shader->input_mask = 0xb;
    shader->output_mask = 1;
}

extern "C" void emit_triangle(nvn_direct_shader* shader, int indirect, int primitive) {
    using namespace Shader;
    namespace SPIRV = Shader::Backend::SPIRV;
    ObjectPool<IR::Inst> pool;
    IR::Block block{pool};
    IR::Program program;
    program.stage = Stage::Mesh;
    program.workgroup_size = {1, 1, 1};
    program.blocks = {&block};
    program.post_order_blocks = {&block};
    program.syntax_list = {{{.block = &block}, IR::AbstractSyntaxNode::Type::Block},
                           {{}, IR::AbstractSyntaxNode::Type::Return}};
    program.mesh.max_vertices = primitive ? 128 : 3;
    program.mesh.max_primitives = primitive ? 64 : 1;
    program.mesh.topology = 4;
    for (const auto attribute : {IR::Attribute::PositionX, IR::Attribute::PositionY,
                                 IR::Attribute::PositionZ, IR::Attribute::PositionW,
                                 IR::Attribute::Generic0X, IR::Attribute::Generic0Y,
                                 IR::Attribute::Generic0Z, IR::Attribute::Generic0W}) {
        if (!primitive || !IR::IsGeneric(attribute)) {
            program.mesh.vertex_lines.push_back(static_cast<u32>(attribute));
        }
    }
    if (primitive) {
        for (const auto attribute : PrimitiveLines) {
            program.mesh.primitive_lines.push_back(static_cast<u32>(attribute));
        }
    }
    program.info.is_mesh = true;
    program.info.uses_workgroup_id = true;
    program.info.uses_local_invocation_id = true;
    IR::IREmitter ir{block};
    ir.Prologue();
    const auto group = ir.IsbeRead(ir.Imm32(0));
    for (u32 vertex = 0; vertex < 3; ++vertex) {
        const float values[]{vertex == 1 ? 3.f : -1.f, vertex == 2 ? 3.f : -1.f, 0.5f, 1.f,
                             0.f, 1.f, 0.f, 1.f};
        for (u32 line = 0; line < program.mesh.vertex_lines.size(); ++line) {
            ir.IsbeWriteAttribute(ir.Imm32((32 * line + vertex) * 4),
                                  ir.Imm32(std::bit_cast<u32>(values[line])));
        }
        ir.IsbeWriteMapU8(ir.Imm32(4 + vertex), ir.Imm32(vertex));
    }
    if (primitive) {
        for (u32 line = 0; line < 4; ++line) {
            ir.IsbeWriteAttribute(ir.Imm32((128 * 4 + 32 * line) * 4),
                                  ir.Imm32(std::bit_cast<u32>(line >= 2 ? 1.f : 0.f)));
        }
    }
    ir.IsbeWriteMapU32(ir.Imm32(3), IR::U32{ir.Select(ir.IEqual(group, ir.Imm32(7)),
                                                      ir.Imm32(1), ir.Imm32(0))});
    ir.Epilogue();
    Profile profile;
    profile.supported_spirv = 0x00010500;
    RuntimeInfo runtime;
    runtime.mesh_as_compute = true;
    runtime.mesh_base_from_output = indirect != 0;
    runtime.mesh_output_binding = NVN_DIRECT_MESH_OUTPUT_SLOT;
    Backend::Bindings bindings;
    static std::vector<u32> variants[2][2], vertices[2];
    auto& compute = variants[primitive][indirect];
    if (compute.empty()) {
        compute = SPIRV::EmitSPIRV(profile, runtime, program, bindings);
    }
    auto& vertex = vertices[primitive];
    if (vertex.empty()) {
        vertex = SPIRV::EmitMeshEmulationVertex(profile, program.mesh,
                                                runtime.mesh_output_binding, ~0U, false);
    }
    static nvn_direct_shader_desc output{.kind = NVN_DIRECT_DESC_MESH_OUTPUT,
                                         .vk_type = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER,
                                         .binding = NVN_DIRECT_MESH_OUTPUT_SLOT,
                                         .count = 1,
                                         .is_written = 1};
    shader->spirv = compute.data();
    shader->spirv_words = compute.size();
    shader->mesh_vertex = vertex.data();
    shader->mesh_vertex_words = vertex.size();
    shader->mesh_block_words = SPIRV::MeshEmulationBlockWords(program.mesh);
    shader->mesh_group_vertices = program.mesh.max_primitives * 3;
    shader->mesh_topology = 2;
    shader->mesh_generics = primitive ? 0 : 1;
    shader->per_primitive_outputs = primitive ? 0xb : 0;
    shader->local[0] = shader->local[1] = shader->local[2] = 1;
    shader->descs = &output;
    shader->desc_count = 1;
}
