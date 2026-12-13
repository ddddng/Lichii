// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

// A program that stores attributes by index takes its outputs from the header's output map. An
// attribute it also stores directly stays an output when the map leaves it out, so the backend
// declares it: the SPIR-V backend would otherwise emit the store to an output it never defined.
// A geometry passthrough the translation lowers stores the position itself, so it needs this
// too. The programs are written by hand from the instruction encodings.

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <optional>
#include <string>
#include <vector>

#include <catch2/catch_test_macros.hpp>
#include <fmt/format.h>

#include "shader_recompiler/backend/bindings.h"
#include "shader_recompiler/backend/spirv/emit_spirv.h"
#include "shader_recompiler/environment.h"
#include "shader_recompiler/frontend/ir/attribute.h"
#include "shader_recompiler/frontend/maxwell/control_flow.h"
#include "shader_recompiler/frontend/maxwell/translate_program.h"
#include "shader_recompiler/host_translate_info.h"
#include "shader_recompiler/object_pool.h"
#include "shader_recompiler/profile.h"
#include "shader_recompiler/program_header.h"
#include "shader_recompiler/runtime_info.h"

namespace {

using Shader::Stage;
using Shader::IR::Attribute;

constexpr u64 Sched = 0x001F8000FC0007E0ULL;
constexpr u64 Exit = 0xE30000000007000FULL;

constexpr u32 PositionXAddress = 0x070;
constexpr u32 Generic0Address = 0x080;
constexpr u32 Generic2Address = 0x0a0;
constexpr u32 LayerAddress = 0x064;
constexpr u32 PointSizeAddress = 0x06c;
constexpr u32 ClipDistance0Address = 0x2c0;

/// AST.32 a[address], R0 of vertex RZ
constexpr u64 StoreAttribute(u32 address) {
    return 0xEFF07F800007FF00ULL | (static_cast<u64>(address) << 20);
}
/// AST.32 a[R1 + address], R0 of vertex RZ: an indexed attribute store
constexpr u64 StoreAttributeIndexed(u32 address) {
    return 0xEFF07F8000070100ULL | (static_cast<u64>(address) << 20);
}

constexpr u32 OpVariable = 59;
constexpr u32 OpDecorate = 71;
constexpr u32 DecorationBuiltIn = 11;
constexpr u32 StorageClassOutput = 3;
constexpr u32 BuiltInPosition = 0;
constexpr u32 BuiltInPointSize = 1;
constexpr u32 BuiltInClipDistance = 3;
constexpr u32 BuiltInLayer = 9;

class HandWrittenEnvironment final : public Shader::Environment {
public:
    HandWrittenEnvironment(Stage stage_, bool passthrough, const std::vector<u64>& instructions) {
        stage = stage_;
        start_address = 0;
        code_base = sizeof(Shader::ProgramHeader);
        if (stage == Stage::Geometry) {
            sph.common3.output_topology.Assign(Shader::OutputTopology::TriangleStrip);
            sph.common4.max_output_vertices.Assign(3);
            sph.common0.geometry_passthrough.Assign(passthrough ? 1 : 0);
        }
        // The output map lists generics 0 and 1, and no position.
        sph.vtg.omap_generic_vector[0] = 0xff;
        // A scheduling word wherever the decoder expects one.
        u32 address = code_base;
        std::size_t next = 0;
        while (next < instructions.size()) {
            code.push_back(address % 32 == 0 ? Sched : instructions[next++]);
            address += sizeof(u64);
        }
    }

    u32 CfgOffset() const {
        return code_base;
    }

    u64 ReadInstruction(u32 address) override {
        if (address < code_base) {
            return 0;
        }
        const std::size_t index = (address - code_base) / sizeof(u64);
        return index < code.size() ? code[index] : 0;
    }
    u32 ReadCbufValue(u32, u32) override {
        return 0;
    }
    Shader::TextureType ReadTextureType(u32) override {
        return Shader::TextureType::Color2D;
    }
    Shader::TexturePixelFormat ReadTexturePixelFormat(u32) override {
        return {};
    }
    bool IsTexturePixelFormatInteger(u32) override {
        return false;
    }
    u32 ReadViewportTransformState() override {
        return 0;
    }
    u32 TextureBoundBuffer() const override {
        return 0;
    }
    u32 LocalMemorySize() const override {
        return 0;
    }
    u32 SharedMemorySize() const override {
        return 0;
    }
    std::array<u32, 3> WorkgroupSize() const override {
        return {32, 1, 1};
    }
    bool HasHLEMacroState() const override {
        return false;
    }
    std::optional<Shader::ReplaceConstant> GetReplaceConstBuffer(u32, u32) override {
        return std::nullopt;
    }
    void Dump(u64, u64) override {}

private:
    std::vector<u64> code;
    u32 code_base{};
};

struct Translation {
    Shader::ObjectPool<Shader::IR::Inst> inst_pool{8192};
    Shader::ObjectPool<Shader::IR::Block> block_pool{32};
    Shader::ObjectPool<Shader::Maxwell::Flow::Block> flow_pool{32};

    /// Translates without host passthrough support, so a passthrough program is lowered.
    Shader::IR::Program Translate(HandWrittenEnvironment& env) {
        Shader::Maxwell::Flow::CFG cfg{env, flow_pool, env.CfgOffset()};
        return Shader::Maxwell::TranslateProgram(inst_pool, block_pool, env, cfg,
                                                 Shader::HostTranslateInfo{});
    }
};

struct Case {
    const char* name;
    Stage stage;
    bool passthrough;
    std::vector<u64> program;
};

std::vector<u32> EmitSpirv(Shader::IR::Program& program, const char* name) {
    Shader::Profile profile{};
    profile.supported_spirv = 0x00010600;
    profile.max_user_clip_distances = 8;
    Shader::Backend::Bindings bindings;
    std::vector<u32> code{Shader::Backend::SPIRV::EmitSPIRV(profile, {}, program, bindings)};
    if (const char* const output_dir{std::getenv("EDEN_INDEXED_STORES_TEST_OUTPUT")}) {
        std::ofstream file{std::filesystem::path{output_dir} / fmt::format("{}.spv", name),
                           std::ios::binary};
        file.write(reinterpret_cast<const char*>(code.data()),
                   static_cast<std::streamsize>(code.size() * sizeof(u32)));
    }
    return code;
}

/// Whether the module has an output variable decorated as this built-in. A geometry program also
/// has the built-in as an input, which does not count.
bool HasOutputBuiltIn(const std::vector<u32>& code, u32 built_in) {
    std::vector<u32> decorated;
    std::vector<u32> outputs;
    for (std::size_t word = 5; word < code.size();) {
        const u32 opcode{code[word] & 0xffff};
        const u32 count{code[word] >> 16};
        if (count == 0 || word + count > code.size()) {
            break;
        }
        if (opcode == OpDecorate && count == 4 && code[word + 2] == DecorationBuiltIn &&
            code[word + 3] == built_in) {
            decorated.push_back(code[word + 1]);
        } else if (opcode == OpVariable && count >= 4 && code[word + 3] == StorageClassOutput) {
            outputs.push_back(code[word + 2]);
        }
        word += count;
    }
    return std::ranges::any_of(
        decorated, [&](u32 id) { return std::ranges::find(outputs, id) != outputs.end(); });
}

} // Anonymous namespace

TEST_CASE("A position stored next to indexed stores stays an output the map leaves out",
          "[shader][indexed_stores]") {
    const std::vector<Case> cases{
        {"tess_eval",
         Stage::TessellationEval,
         false,
         {StoreAttributeIndexed(Generic0Address), StoreAttribute(PositionXAddress), Exit}},
        {"geometry",
         Stage::Geometry,
         false,
         {StoreAttributeIndexed(Generic0Address), StoreAttribute(PositionXAddress), Exit}},
        {"geometry_passthrough",
         Stage::Geometry,
         true,
         {StoreAttributeIndexed(Generic0Address), StoreAttribute(PositionXAddress), Exit}},
        // The lowered passthrough copies the position itself.
        {"geometry_passthrough_indexed_only",
         Stage::Geometry,
         true,
         {StoreAttributeIndexed(Generic0Address), Exit}},
    };
    for (const Case& test : cases) {
        CAPTURE(test.name);
        HandWrittenEnvironment env{test.stage, test.passthrough, test.program};
        Translation translation;
        Shader::IR::Program program{translation.Translate(env)};
        REQUIRE(program.info.stores_indexed_attributes);
        // The map's outputs stay, written or not.
        CHECK(program.info.stores[Attribute::Generic0X]);
        CHECK(program.info.stores[Attribute::Generic1W]);
        if (!test.passthrough) {
            // A lowered passthrough copies every generic, so only the others leave it out.
            CHECK_FALSE(program.info.stores[Attribute::Generic2X]);
        }
        CHECK(program.info.stores[Attribute::PositionX]);
        if (!program.info.stores[Attribute::PositionX]) {
            continue; // emitting would store to an undeclared output
        }
        const std::vector<u32> code{EmitSpirv(program, test.name)};
        REQUIRE_FALSE(code.empty());
        CHECK(HasOutputBuiltIn(code, BuiltInPosition));
    }
}

TEST_CASE("A generic stored directly next to indexed stores stays an output the map leaves out",
          "[shader][indexed_stores]") {
    HandWrittenEnvironment env{Stage::Geometry,
                               false,
                               {StoreAttributeIndexed(Generic0Address),
                                StoreAttribute(Generic2Address), StoreAttribute(PositionXAddress),
                                Exit}};
    Translation translation;
    Shader::IR::Program program{translation.Translate(env)};
    REQUIRE(program.info.stores_indexed_attributes);
    CHECK(program.info.stores[Attribute::Generic2X]);
    CHECK_FALSE(program.info.stores[Attribute::Generic2Y]);
    CHECK(program.info.stores[Attribute::Generic1X]);
    REQUIRE(program.info.stores[Attribute::PositionX]);
    CHECK_FALSE(EmitSpirv(program, "geometry_direct_generic").empty());
}

TEST_CASE("Other built-ins stored next to indexed stores stay outputs the map leaves out",
          "[shader][indexed_stores]") {
    struct BuiltInCase {
        const char* name;
        Stage stage;
        u32 address;
        Attribute attribute;
        u32 built_in;
    };
    const std::vector<BuiltInCase> cases{
        {"geometry_point_size", Stage::Geometry, PointSizeAddress, Attribute::PointSize,
         BuiltInPointSize},
        {"geometry_layer", Stage::Geometry, LayerAddress, Attribute::Layer, BuiltInLayer},
        {"geometry_clip_distance", Stage::Geometry, ClipDistance0Address, Attribute::ClipDistance0,
         BuiltInClipDistance},
        {"tess_eval_clip_distance", Stage::TessellationEval, ClipDistance0Address,
         Attribute::ClipDistance0, BuiltInClipDistance},
    };
    for (const BuiltInCase& test : cases) {
        CAPTURE(test.name);
        HandWrittenEnvironment env{
            test.stage,
            false,
            {StoreAttributeIndexed(Generic0Address), StoreAttribute(test.address), Exit}};
        Translation translation;
        Shader::IR::Program program{translation.Translate(env)};
        REQUIRE(program.info.stores_indexed_attributes);
        CHECK(program.info.stores[test.attribute]);
        if (!program.info.stores[test.attribute]) {
            continue; // emitting would store to an undeclared output
        }
        const std::vector<u32> code{EmitSpirv(program, test.name)};
        REQUIRE_FALSE(code.empty());
        CHECK(HasOutputBuiltIn(code, test.built_in));
    }
}
