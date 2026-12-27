#include "program_expansion_fixture.h"

#include <neograph/program/program.h>

#include <gtest/gtest.h>

#include <array>
#include <atomic>
#include <cstdint>
#include <cstring>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

namespace {

using neograph::json;
using namespace neograph::graph;
using namespace neograph::program;
using namespace neograph::program_test;

// Deterministic MVP WebAssembly 1.0 binary encoder for self-contained tests.
class WasmBuilder {
public:
    struct FuncType {
        std::vector<std::uint8_t> params;
        std::vector<std::uint8_t> results;
    };

    struct ImportEntry {
        std::string  module_name;
        std::string  field_name;
        std::uint8_t kind     = 0x00;  // func
        std::uint32_t type_idx = 0;
    };

    struct GlobalEntry {
        std::uint8_t valtype = 0x7F;  // i32
        bool         is_mut  = true;
        std::int32_t init_i32 = 0;
    };

    struct ExportEntry {
        std::string   name;
        std::uint8_t  kind  = 0x00;
        std::uint32_t index = 0;
    };

    struct FuncBody {
        std::uint32_t             type_idx = 0;
        std::vector<std::uint8_t> local_i32_count_groups;  // each entry adds N i32 locals
        std::vector<std::uint8_t> code;
    };

    struct DataSeg {
        std::uint32_t offset = 0;
        std::string   bytes;
    };

    static constexpr std::uint8_t kI32 = 0x7F;
    static constexpr std::uint8_t kI64 = 0x7E;

    std::vector<FuncType>     types;
    std::vector<ImportEntry>  imports;
    std::uint32_t             mem_init_pages = 1;
    std::optional<std::uint32_t> mem_max_pages;
    bool                      has_memory = true;
    std::vector<GlobalEntry>  globals;
    std::vector<ExportEntry>  exports;
    std::optional<std::uint32_t> start_func_idx;
    std::vector<FuncBody>     funcs;
    std::vector<DataSeg>      data_segments;

    static void push_uleb(std::vector<std::uint8_t>& out, std::uint32_t value) {
        do {
            std::uint8_t byte = static_cast<std::uint8_t>(value & 0x7Fu);
            value >>= 7u;
            if (value != 0) byte |= 0x80u;
            out.push_back(byte);
        } while (value != 0);
    }

    static void push_sleb32(std::vector<std::uint8_t>& out, std::int32_t value) {
        bool more = true;
        while (more) {
            std::uint8_t byte = static_cast<std::uint8_t>(value & 0x7F);
            value >>= 7;
            if ((value == 0 && (byte & 0x40) == 0) || (value == -1 && (byte & 0x40) != 0)) {
                more = false;
            } else {
                byte |= 0x80u;
            }
            out.push_back(byte);
        }
    }

    static void push_sleb64(std::vector<std::uint8_t>& out, std::int64_t value) {
        bool more = true;
        while (more) {
            std::uint8_t byte = static_cast<std::uint8_t>(value & 0x7F);
            value >>= 7;
            if ((value == 0 && (byte & 0x40) == 0) || (value == -1 && (byte & 0x40) != 0)) {
                more = false;
            } else {
                byte |= 0x80u;
            }
            out.push_back(byte);
        }
    }

    static void push_str(std::vector<std::uint8_t>& out, std::string_view s) {
        push_uleb(out, static_cast<std::uint32_t>(s.size()));
        out.insert(out.end(), s.begin(), s.end());
    }

    static void emit_section(std::vector<std::uint8_t>&       out,
                             std::uint8_t                     id,
                             const std::vector<std::uint8_t>& payload) {
        out.push_back(id);
        push_uleb(out, static_cast<std::uint32_t>(payload.size()));
        out.insert(out.end(), payload.begin(), payload.end());
    }

    std::vector<std::uint8_t> build() const {
        std::vector<std::uint8_t> out{0x00, 0x61, 0x73, 0x6D, 0x01, 0x00, 0x00, 0x00};

        if (!types.empty()) {
            std::vector<std::uint8_t> sec;
            push_uleb(sec, static_cast<std::uint32_t>(types.size()));
            for (const auto& t : types) {
                sec.push_back(0x60);
                push_uleb(sec, static_cast<std::uint32_t>(t.params.size()));
                sec.insert(sec.end(), t.params.begin(), t.params.end());
                push_uleb(sec, static_cast<std::uint32_t>(t.results.size()));
                sec.insert(sec.end(), t.results.begin(), t.results.end());
            }
            emit_section(out, 1, sec);
        }

        if (!imports.empty()) {
            std::vector<std::uint8_t> sec;
            push_uleb(sec, static_cast<std::uint32_t>(imports.size()));
            for (const auto& imp : imports) {
                push_str(sec, imp.module_name);
                push_str(sec, imp.field_name);
                sec.push_back(imp.kind);
                push_uleb(sec, imp.type_idx);
            }
            emit_section(out, 2, sec);
        }

        if (!funcs.empty()) {
            std::vector<std::uint8_t> sec;
            push_uleb(sec, static_cast<std::uint32_t>(funcs.size()));
            for (const auto& f : funcs) push_uleb(sec, f.type_idx);
            emit_section(out, 3, sec);
        }

        if (has_memory) {
            std::vector<std::uint8_t> sec;
            push_uleb(sec, 1);
            if (mem_max_pages) {
                sec.push_back(0x01);
                push_uleb(sec, mem_init_pages);
                push_uleb(sec, *mem_max_pages);
            } else {
                sec.push_back(0x00);
                push_uleb(sec, mem_init_pages);
            }
            emit_section(out, 5, sec);
        }

        if (!globals.empty()) {
            std::vector<std::uint8_t> sec;
            push_uleb(sec, static_cast<std::uint32_t>(globals.size()));
            for (const auto& g : globals) {
                sec.push_back(g.valtype);
                sec.push_back(g.is_mut ? 0x01 : 0x00);
                sec.push_back(0x41);  // i32.const
                push_sleb32(sec, g.init_i32);
                sec.push_back(0x0B);
            }
            emit_section(out, 6, sec);
        }

        if (!exports.empty()) {
            std::vector<std::uint8_t> sec;
            push_uleb(sec, static_cast<std::uint32_t>(exports.size()));
            for (const auto& e : exports) {
                push_str(sec, e.name);
                sec.push_back(e.kind);
                push_uleb(sec, e.index);
            }
            emit_section(out, 7, sec);
        }

        if (start_func_idx) {
            std::vector<std::uint8_t> sec;
            push_uleb(sec, *start_func_idx);
            emit_section(out, 8, sec);
        }

        if (!funcs.empty()) {
            std::vector<std::uint8_t> sec;
            push_uleb(sec, static_cast<std::uint32_t>(funcs.size()));
            for (const auto& f : funcs) {
                std::vector<std::uint8_t> body;
                push_uleb(body, static_cast<std::uint32_t>(f.local_i32_count_groups.size()));
                for (const auto cnt : f.local_i32_count_groups) {
                    push_uleb(body, cnt);
                    body.push_back(kI32);
                }
                body.insert(body.end(), f.code.begin(), f.code.end());
                body.push_back(0x0B);  // end
                push_uleb(sec, static_cast<std::uint32_t>(body.size()));
                sec.insert(sec.end(), body.begin(), body.end());
            }
            emit_section(out, 10, sec);
        }

        if (!data_segments.empty()) {
            std::vector<std::uint8_t> sec;
            push_uleb(sec, static_cast<std::uint32_t>(data_segments.size()));
            for (const auto& d : data_segments) {
                sec.push_back(0x00);  // memory 0 active
                sec.push_back(0x41);  // i32.const
                push_sleb32(sec, static_cast<std::int32_t>(d.offset));
                sec.push_back(0x0B);
                push_str(sec, d.bytes);
            }
            emit_section(out, 11, sec);
        }

        return out;
    }
};

std::string encode_wasm(const std::vector<std::uint8_t>& bytes) {
    return wasm_encode_base64(
        std::string_view(reinterpret_cast<const char*>(bytes.data()), bytes.size()));
}

void append_i32_const(std::vector<std::uint8_t>& code, std::int32_t value) {
    code.push_back(0x41);
    WasmBuilder::push_sleb32(code, value);
}

void append_i64_const(std::vector<std::uint8_t>& code, std::int64_t value) {
    code.push_back(0x42);
    WasmBuilder::push_sleb64(code, value);
}

// Standard bump-pointer alloc(size: i32) -> i32 using global 0 (starting at 4096).
WasmBuilder::FuncBody make_bump_alloc_body() {
    WasmBuilder::FuncBody b;
    b.type_idx = 0;  // (i32) -> i32
    b.local_i32_count_groups = {1};  // local 1 = ptr
    b.code = {
        0x23, 0x00,  // global.get 0
        0x21, 0x01,  // local.set 1
        0x23, 0x00,  // global.get 0
        0x20, 0x00,  // local.get 0
        0x6A,        // i32.add
        0x24, 0x00,  // global.set 0
        0x20, 0x01,  // local.get 1
    };
    return b;
}

std::vector<std::uint8_t> pack_ptr_len_code(std::uint32_t ptr, std::uint32_t len) {
    std::vector<std::uint8_t> code;
    const std::int64_t packed =
        static_cast<std::int64_t>((static_cast<std::uint64_t>(ptr) << 32u) | len);
    append_i64_const(code, packed);
    return code;
}

// Returns fixed JSON string stored at offset 1024 in memory.
std::vector<std::uint8_t> build_static_return_wasm(std::string_view json_output,
                                                   std::string_view entry_name = "run") {
    WasmBuilder wb;
    wb.types = {{{WasmBuilder::kI32}, {WasmBuilder::kI32}},
                {{WasmBuilder::kI32, WasmBuilder::kI32}, {WasmBuilder::kI64}}};
    wb.globals = {{WasmBuilder::kI32, true, 4096}};
    wb.funcs.push_back(make_bump_alloc_body());

    WasmBuilder::FuncBody entry;
    entry.type_idx = 1;
    entry.code     = pack_ptr_len_code(1024u, static_cast<std::uint32_t>(json_output.size()));
    wb.funcs.push_back(std::move(entry));

    wb.exports = {{"memory", 0x02, 0}, {"alloc", 0x00, 0}, {std::string(entry_name), 0x00, 1}};
    wb.data_segments = {{1024u, std::string(json_output)}};
    return wb.build();
}

#if defined(NEOGRAPH_PROGRAM_TESTS_HAVE_WASM_NODES)
// Scans input bytes [in_ptr, in_ptr + in_len) for `match_byte`; returns `hit_json` (at 1024)
// if found, otherwise `miss_json` (at 2048).
std::vector<std::uint8_t> build_byte_scanner_wasm(std::uint8_t     match_byte,
                                                  std::string_view hit_json,
                                                  std::string_view miss_json,
                                                  std::string_view entry_name = "run") {
    WasmBuilder wb;
    wb.types = {{{WasmBuilder::kI32}, {WasmBuilder::kI32}},
                {{WasmBuilder::kI32, WasmBuilder::kI32}, {WasmBuilder::kI64}}};
    wb.globals = {{WasmBuilder::kI32, true, 4096}};
    wb.funcs.push_back(make_bump_alloc_body());

    WasmBuilder::FuncBody entry;
    entry.type_idx               = 1;  // (in_ptr=0, in_len=1) -> i64
    entry.local_i32_count_groups = {1};  // local 2 = i
    auto& c                      = entry.code;
    // i = 0;
    append_i32_const(c, 0);
    c.insert(c.end(), {0x21, 0x02});  // local.set 2
    // block $done (0x02 0x40) -> loop $L (0x03 0x40)
    c.insert(c.end(), {0x02, 0x40, 0x03, 0x40});
    // if (i >= in_len) br $done (depth 1)
    c.insert(c.end(), {0x20, 0x02, 0x20, 0x01, 0x4E, 0x0D, 0x01});  // i32.ge_u; br_if 1
    // if (mem[in_ptr + i] == match_byte) return hit_json;
    c.insert(c.end(), {0x20, 0x00, 0x20, 0x02, 0x6A, 0x2D, 0x00, 0x00});  // i32.load8_u
    append_i32_const(c, static_cast<std::int32_t>(match_byte));
    c.insert(c.end(), {0x46, 0x04, 0x40});  // i32.eq; if void
    auto hit_code = pack_ptr_len_code(1024u, static_cast<std::uint32_t>(hit_json.size()));
    c.insert(c.end(), hit_code.begin(), hit_code.end());
    c.push_back(0x0F);  // return
    c.push_back(0x0B);  // end if
    // i = i + 1; br $L (depth 0)
    c.insert(c.end(), {0x20, 0x02});
    append_i32_const(c, 1);
    c.insert(c.end(), {0x6A, 0x21, 0x02, 0x0C, 0x00});
    c.insert(c.end(), {0x0B, 0x0B});  // end loop, end block
    auto miss_code = pack_ptr_len_code(2048u, static_cast<std::uint32_t>(miss_json.size()));
    c.insert(c.end(), miss_code.begin(), miss_code.end());

    wb.funcs.push_back(std::move(entry));
    wb.exports = {{"memory", 0x02, 0}, {"alloc", 0x00, 0}, {std::string(entry_name), 0x00, 1}};
    wb.data_segments = {{1024u, std::string(hit_json)}, {2048u, std::string(miss_json)}};
    return wb.build();
}

std::vector<std::uint8_t> build_infinite_loop_entry_wasm() {
    WasmBuilder wb;
    wb.types = {{{WasmBuilder::kI32}, {WasmBuilder::kI32}},
                {{WasmBuilder::kI32, WasmBuilder::kI32}, {WasmBuilder::kI64}}};
    wb.globals = {{WasmBuilder::kI32, true, 4096}};
    wb.funcs.push_back(make_bump_alloc_body());
    WasmBuilder::FuncBody entry;
    entry.type_idx = 1;
    entry.code     = {0x03, 0x40, 0x0C, 0x00, 0x0B};  // loop { br 0 }
    auto fallback  = pack_ptr_len_code(1024u, 2u);
    entry.code.insert(entry.code.end(), fallback.begin(), fallback.end());
    wb.funcs.push_back(std::move(entry));
    wb.exports = {{"memory", 0x02, 0}, {"alloc", 0x00, 0}, {"run", 0x00, 1}};
    return wb.build();
}

std::vector<std::uint8_t> build_infinite_loop_alloc_wasm() {
    WasmBuilder wb;
    wb.types = {{{WasmBuilder::kI32}, {WasmBuilder::kI32}},
                {{WasmBuilder::kI32, WasmBuilder::kI32}, {WasmBuilder::kI64}}};
    wb.funcs.push_back(WasmBuilder::FuncBody{
        0, {}, {0x03, 0x40, 0x0C, 0x00, 0x0B, 0x41, 0x00}});  // loop { br 0 }; i32.const 0
    wb.funcs.push_back(WasmBuilder::FuncBody{1, {}, pack_ptr_len_code(0u, 0u)});
    wb.exports = {{"memory", 0x02, 0}, {"alloc", 0x00, 0}, {"run", 0x00, 1}};
    return wb.build();
}

std::vector<std::uint8_t> build_oob_memory_wasm() {
    WasmBuilder wb;
    wb.types = {{{WasmBuilder::kI32}, {WasmBuilder::kI32}},
                {{WasmBuilder::kI32, WasmBuilder::kI32}, {WasmBuilder::kI64}}};
    wb.globals = {{WasmBuilder::kI32, true, 4096}};
    wb.funcs.push_back(make_bump_alloc_body());
    WasmBuilder::FuncBody entry;
    entry.type_idx = 1;
    append_i32_const(entry.code, 0x10000000);
    entry.code.insert(entry.code.end(), {0x28, 0x02, 0x00, 0x1A});  // i32.load; drop
    auto ret = pack_ptr_len_code(1024u, 2u);
    entry.code.insert(entry.code.end(), ret.begin(), ret.end());
    wb.funcs.push_back(std::move(entry));
    wb.exports = {{"memory", 0x02, 0}, {"alloc", 0x00, 0}, {"run", 0x00, 1}};
    return wb.build();
}

std::vector<std::uint8_t> build_memory_grow_trap_wasm(std::int32_t grow_pages) {
    WasmBuilder wb;
    wb.types = {{{WasmBuilder::kI32}, {WasmBuilder::kI32}},
                {{WasmBuilder::kI32, WasmBuilder::kI32}, {WasmBuilder::kI64}}};
    wb.globals = {{WasmBuilder::kI32, true, 4096}};
    wb.funcs.push_back(make_bump_alloc_body());
    WasmBuilder::FuncBody entry;
    entry.type_idx = 1;
    append_i32_const(entry.code, grow_pages);
    entry.code.insert(entry.code.end(), {0x40, 0x00, 0x1A});  // memory.grow; drop (may return -1)
    // Attempt to write beyond page 2 (offset 131072) -> traps if max_memory_pages <= 2.
    append_i32_const(entry.code, 131072);
    append_i32_const(entry.code, 42);
    entry.code.insert(entry.code.end(), {0x36, 0x02, 0x00});
    auto ret = pack_ptr_len_code(1024u, 2u);
    entry.code.insert(entry.code.end(), ret.begin(), ret.end());
    wb.funcs.push_back(std::move(entry));
    wb.exports = {{"memory", 0x02, 0}, {"alloc", 0x00, 0}, {"run", 0x00, 1}};
    return wb.build();
}

std::vector<std::uint8_t> build_stack_overflow_wasm() {
    WasmBuilder wb;
    wb.types = {{{WasmBuilder::kI32}, {WasmBuilder::kI32}},
                {{WasmBuilder::kI32, WasmBuilder::kI32}, {WasmBuilder::kI64}}};
    wb.globals = {{WasmBuilder::kI32, true, 4096}};
    wb.funcs.push_back(make_bump_alloc_body());
    WasmBuilder::FuncBody entry;
    entry.type_idx = 1;
    entry.code     = {0x20, 0x00, 0x20, 0x01, 0x10, 0x01};  // call self (func 1)
    wb.funcs.push_back(std::move(entry));
    wb.exports = {{"memory", 0x02, 0}, {"alloc", 0x00, 0}, {"run", 0x00, 1}};
    return wb.build();
}

std::vector<std::uint8_t> build_div_zero_wasm() {
    WasmBuilder wb;
    wb.types = {{{WasmBuilder::kI32}, {WasmBuilder::kI32}},
                {{WasmBuilder::kI32, WasmBuilder::kI32}, {WasmBuilder::kI64}}};
    wb.globals = {{WasmBuilder::kI32, true, 4096}};
    wb.funcs.push_back(make_bump_alloc_body());
    WasmBuilder::FuncBody entry;
    entry.type_idx = 1;
    append_i32_const(entry.code, 10);
    append_i32_const(entry.code, 0);
    entry.code.insert(entry.code.end(), {0x6D, 0x1A});  // i32.div_s; drop
    auto ret = pack_ptr_len_code(1024u, 2u);
    entry.code.insert(entry.code.end(), ret.begin(), ret.end());
    wb.funcs.push_back(std::move(entry));
    wb.exports = {{"memory", 0x02, 0}, {"alloc", 0x00, 0}, {"run", 0x00, 1}};
    return wb.build();
}

std::vector<std::uint8_t> build_unreachable_wasm() {
    WasmBuilder wb;
    wb.types = {{{WasmBuilder::kI32}, {WasmBuilder::kI32}},
                {{WasmBuilder::kI32, WasmBuilder::kI32}, {WasmBuilder::kI64}}};
    wb.globals = {{WasmBuilder::kI32, true, 4096}};
    wb.funcs.push_back(make_bump_alloc_body());
    WasmBuilder::FuncBody entry;
    entry.type_idx = 1;
    entry.code     = {0x00};  // unreachable
    auto ret       = pack_ptr_len_code(1024u, 2u);
    entry.code.insert(entry.code.end(), ret.begin(), ret.end());
    wb.funcs.push_back(std::move(entry));
    wb.exports = {{"memory", 0x02, 0}, {"alloc", 0x00, 0}, {"run", 0x00, 1}};
    return wb.build();
}

std::vector<std::uint8_t> build_custom_return_slice_wasm(std::uint32_t out_ptr,
                                                         std::uint32_t out_len) {
    WasmBuilder wb;
    wb.types = {{{WasmBuilder::kI32}, {WasmBuilder::kI32}},
                {{WasmBuilder::kI32, WasmBuilder::kI32}, {WasmBuilder::kI64}}};
    wb.globals = {{WasmBuilder::kI32, true, 4096}};
    wb.funcs.push_back(make_bump_alloc_body());
    WasmBuilder::FuncBody entry;
    entry.type_idx = 1;
    entry.code     = pack_ptr_len_code(out_ptr, out_len);
    wb.funcs.push_back(std::move(entry));
    wb.exports = {{"memory", 0x02, 0}, {"alloc", 0x00, 0}, {"run", 0x00, 1}};
    return wb.build();
}
#endif

RegistrySnapshot wasm_test_registry(ExecutionGuarantee) {
    RegistrySnapshotBuilder builder;
    builder.add_core_wasm_node(manifest(ExecutableKind::Node, std::string(CORE_WASM_NODE_NAME), '1'));
    builder.add_core_wasm_condition(
        manifest(ExecutableKind::Condition, std::string(CORE_WASM_CONDITION_NAME), 'c'));
    builder.add_reducer(manifest(ExecutableKind::Reducer, "overwrite", '2'),
                        [](const json&, const json& incoming) { return incoming; });
    builder.add_reducer(manifest(ExecutableKind::Reducer, "append", 'a'),
                        [](const json& current, const json& incoming) {
                            json out = current.is_array() ? current : json::array();
                            if (incoming.is_array()) {
                                for (const auto& item : incoming) out.push_back(item);
                            } else {
                                out.push_back(incoming);
                            }
                            return out;
                        });
    return std::move(builder).build();
}

using WasmAdmittedRuntime = BasicAdmittedRuntime<wasm_test_registry>;

json wasm_program_document(json definition) {
    return json{
        {"program_schema_version", 1},
        {"input_contract", json{{"schema_version", 1}, {"schema", json::object()}}},
        {"output_contract", json{{"schema_version", 1}, {"schema", json::object()}}},
        {"root",
         json{{"op", "call_core"}, {"name", "main"}, {"definition", std::move(definition)}}},
        {"declared_budget_requirements", budget_requirements()}};
}

#if defined(NEOGRAPH_PROGRAM_TESTS_HAVE_WASM_NODES)
RunBudget wasm_test_budget() {
    return RunBudget{10000, 1000, 1000, 1, 1, 20, 0, 0, 0};
}

json channel_value(const ProgramResult& outcome, std::string_view channel) {
    return outcome.output().at("channels").at(std::string(channel)).at("value");
}

std::string failure_summary(const ProgramResult& outcome) {
    const auto f = outcome.failure();
    if (!f) return {};
    return f->code + ": " + f->message + " " + f->witness.dump();
}
#endif

TEST(ProgramWasmNodesTest, Base64AndSha256HelpersRoundTripAndRejectMalformed) {
    const std::string raw("\x00\x61\x73\x6D\x01\x00\x00\x00", 8);
    const auto        b64 = wasm_encode_base64(raw);
    EXPECT_EQ(b64, "AGFzbQEAAAA=");
    const auto decoded = wasm_decode_base64(b64);
    ASSERT_EQ(decoded.size(), 8u);
    EXPECT_EQ(std::string_view(reinterpret_cast<const char*>(decoded.data()), decoded.size()),
              std::string_view(raw.data(), raw.size()));

    EXPECT_THROW(wasm_decode_base64("ABC"), std::invalid_argument);
    EXPECT_THROW(wasm_decode_base64("AB!D"), std::invalid_argument);
    EXPECT_THROW(wasm_decode_base64("AA=A"), std::invalid_argument);
    EXPECT_THROW(wasm_decode_base64("AAB="), std::invalid_argument);  // non-zero padding bits

    const auto sha = wasm_binary_sha256(raw);
    EXPECT_EQ(sha.size(), 7 + 64);
    EXPECT_EQ(sha.substr(0, 7), "sha256:");
}

TEST(ProgramWasmNodesTest, ResourceLimitsValidationEnforcesPageAndFuelBounds) {
    WasmResourceLimits valid;
    EXPECT_NO_THROW(validate_wasm_resource_limits(valid));

    WasmResourceLimits bad_page = valid;
    bad_page.max_linear_memory_bytes = 10000;
    EXPECT_THROW(validate_wasm_resource_limits(bad_page), std::invalid_argument);

    WasmResourceLimits zero_fuel = valid;
    zero_fuel.max_instruction_fuel = 0;
    EXPECT_THROW(validate_wasm_resource_limits(zero_fuel), std::invalid_argument);

    WasmResourceLimits huge_fuel = valid;
    huge_fuel.max_instruction_fuel = WasmResourceLimits::kMaxInstructionFuel + 1;
    EXPECT_THROW(validate_wasm_resource_limits(huge_fuel), std::invalid_argument);
}

#if defined(NEOGRAPH_PROGRAM_TESTS_HAVE_WASM_NODES)

TEST(ProgramWasmNodesTest, PureWasmNodeAndConditionExecuteAndPreserveRegistryFingerprint) {
    EXPECT_TRUE(wasm_nodes_runtime_available());
    EXPECT_NE(wasm_runtime_identity(), "disabled");

    WasmAdmittedRuntime fixture;

    // 1. Node reads input channel + params, inspects bytes in linear memory, writes reduce & overwrite.
    const auto node_wasm = build_byte_scanner_wasm(
        '!',
        R"({"writes":[{"channel":"trace","value":"bang","mode":"reduce"},{"channel":"out","value":"hit_bang","mode":"overwrite"}]})",
        R"({"writes":{"out":"plain"}})");
    const auto node_b64  = encode_wasm(node_wasm);
    const auto node_sha  = wasm_binary_sha256(
        std::string_view(reinterpret_cast<const char*>(node_wasm.data()), node_wasm.size()));

    // 2. Condition inspects channel value for '#' to route "high" vs "low".
    const auto cond_wasm = build_byte_scanner_wasm(
        '#', R"({"route":"high"})", R"({"route":"low"})", "condition");
    const auto cond_b64 = encode_wasm(cond_wasm);

    // 3. Downstream branch nodes with distinct WASM outputs.
    const auto high_wasm = build_static_return_wasm(R"({"writes":{"branch":"took_high"}})");
    const auto low_wasm  = build_static_return_wasm(R"({"writes":{"branch":"took_low"}})");

    json def{
        {"schema_version", 1},
        {"name", "main"},
        {"channels",
         json{{"trigger", json{{"reducer", "overwrite"}, {"initial", "hello!"}}},
              {"out", json{{"reducer", "overwrite"}, {"initial", ""}}},
              {"trace", json{{"reducer", "append"}, {"initial", json::array()}}},
              {"branch", json{{"reducer", "overwrite"}, {"initial", ""}}}}},
        {"nodes",
         json{{"entry_wasm",
               json{{"type", std::string(CORE_WASM_NODE_NAME)},
                    {"wasm_base64", node_b64},
                    {"wasm_sha256", node_sha},
                    {"abi_version", 1},
                    {"reads", json::array({"trigger"})},
                    {"writes", json::array({"out", "trace"})},
                    {"params", json{{"mode", "fast"}}}}},
              {"high_node",
               json{{"type", std::string(CORE_WASM_NODE_NAME)},
                    {"wasm_base64", encode_wasm(high_wasm)}}},
              {"low_node",
               json{{"type", std::string(CORE_WASM_NODE_NAME)},
                    {"wasm_base64", encode_wasm(low_wasm)}}}}},
        {"edges",
         json::array({json{{"from", "__start__"}, {"to", "entry_wasm"}},
                      json{{"from", "high_node"}, {"to", "__end__"}},
                      json{{"from", "low_node"}, {"to", "__end__"}}})},
        {"conditional_edges",
         json::array({json{
             {"from", "entry_wasm"},
             {"condition", std::string(CORE_WASM_CONDITION_NAME)},
             {"config", json{{"wasm_base64", cond_b64}, {"reads", json::array({"trigger"})}}},
             {"routes", json{{"high", "high_node"}, {"low", "low_node"}}}}})}};

    const ProgramCompiler compiler(fixture.registry, ProgramCompilerConfig{"program-runtime-test/v1"});
    const auto source = ProgramSource::from_cpp_builder("test:wasm", PROGRAM_SCHEMA_VERSION_V1,
                                                        wasm_program_document(def));
    const auto bundle = compiler.compile(source);
    EXPECT_EQ(bundle.execution_guarantee(), ExecutionGuarantee::Strict);
    ASSERT_EQ(bundle.sealed_wasm_artifacts().size(), 4u);

    const auto version = fixture.catalog->admit(
        bundle, ProgramAdmission{"tenant:runtime", fixture.profile, fixture.policy, {}});
    EXPECT_EQ(version.execution_guarantee(), ExecutionGuarantee::Strict);

    // Run 1: trigger="hello!" -> entry_wasm hits '!' -> low route (no '#').
    {
        ProgramInvocation inv{json::object(), wasm_test_budget(), "trace-1", {}};
        inv.requested_run_id = "wasm-run-1";
        const auto outcome = fixture.runtime->start("tenant:runtime", version, inv).wait();
        ASSERT_EQ(outcome.status(), ProgramTerminalStatus::Completed);
        EXPECT_EQ(channel_value(outcome, "out"), "hit_bang");
        EXPECT_EQ(channel_value(outcome, "trace"), json::array({"bang"}));
        EXPECT_EQ(channel_value(outcome, "branch"), "took_low");
    }

    // Run 2: compile another algorithm against the EXACT SAME RegistrySnapshot (fingerprint invariant!).
    json def2 = def;
    def2["channels"]["trigger"]["initial"] = "route#2";
    const auto alt_wasm = build_static_return_wasm(R"({"writes":{"out":"alt_algo"}})");
    def2["nodes"]["entry_wasm"] = json{{"type", std::string(CORE_WASM_NODE_NAME)},
                                       {"wasm_base64", encode_wasm(alt_wasm)}};
    const auto bundle2 = compiler.compile(
        ProgramSource::from_cpp_builder("test:wasm-2", PROGRAM_SCHEMA_VERSION_V1,
                                        wasm_program_document(def2)));
    EXPECT_EQ(bundle2.registry_snapshot_fingerprint(), bundle.registry_snapshot_fingerprint());
    EXPECT_NE(bundle2.id(), bundle.id());
    EXPECT_NE(bundle2.sealed_wasm_artifacts(), bundle.sealed_wasm_artifacts());

    const auto version2 = fixture.catalog->admit(
        bundle2, ProgramAdmission{"tenant:runtime", fixture.profile, fixture.policy, {}});
    ProgramInvocation inv2{json::object(), wasm_test_budget(), "trace-2", {}};
    inv2.requested_run_id = "wasm-run-2";
    const auto outcome2 = fixture.runtime->start("tenant:runtime", version2, inv2).wait();
    ASSERT_EQ(outcome2.status(), ProgramTerminalStatus::Completed);
    EXPECT_EQ(channel_value(outcome2, "out"), "alt_algo");
    EXPECT_EQ(channel_value(outcome2, "branch"), "took_high");
}

TEST(ProgramWasmNodesTest, FuelExhaustionInRunAndAllocTrapsAndRecovers) {
    WasmAdmittedRuntime fixture;

    auto run_wasm_node = [&](const std::vector<std::uint8_t>& wasm, std::uint64_t fuel,
                             std::string run_id) {
        json def{{"schema_version", 1},
                 {"name", "main"},
                 {"channels", json{{"out", json{{"reducer", "overwrite"}, {"initial", ""}}}}},
                 {"nodes",
                  json{{"work",
                        json{{"type", std::string(CORE_WASM_NODE_NAME)},
                             {"wasm_base64", encode_wasm(wasm)},
                             {"resource_limits", json{{"max_instruction_fuel", fuel}}}}}}},
                 {"edges", json::array({json{{"from", "__start__"}, {"to", "work"}},
                                        json{{"from", "work"}, {"to", "__end__"}}})},
                 {"conditional_edges", json::array()}};
        const auto version = fixture.admit_document(wasm_program_document(std::move(def)));
        ProgramInvocation inv{json::object(), wasm_test_budget(), "t", {}};
        inv.requested_run_id = std::move(run_id);
        return fixture.runtime->start("tenant:runtime", version, std::move(inv)).wait();
    };

    const auto loop_run = run_wasm_node(build_infinite_loop_entry_wasm(), 500u, "fuel-loop-run");
    EXPECT_EQ(loop_run.status(), ProgramTerminalStatus::Failed);
    EXPECT_NE(failure_summary(loop_run).find("fuel_exhausted"), std::string::npos);

    const auto loop_alloc =
        run_wasm_node(build_infinite_loop_alloc_wasm(), 500u, "fuel-loop-alloc");
    EXPECT_EQ(loop_alloc.status(), ProgramTerminalStatus::Failed);
    EXPECT_NE(failure_summary(loop_alloc).find("fuel_exhausted"), std::string::npos);

    // Host & runtime recover cleanly on subsequent execution.
    const auto ok_run = run_wasm_node(
        build_static_return_wasm(R"({"writes":{"out":"recovered"}})"), 100000u, "fuel-recovered");
    ASSERT_EQ(ok_run.status(), ProgramTerminalStatus::Completed);
    EXPECT_EQ(channel_value(ok_run, "out"), "recovered");
}

TEST(ProgramWasmNodesTest, TrapsAndBoundsChecksAreContainedWithoutHostCorruption) {
    WasmAdmittedRuntime fixture;
    const ProgramCompiler compiler(fixture.registry, ProgramCompilerConfig{"program-runtime-test/v1"});

    auto run_single = [&](const std::vector<std::uint8_t>& wasm,
                          json                             extra_node_cfg,
                          std::string                      run_id,
                          std::string                      initial_val = "") {
        json node_cfg{{"type", std::string(CORE_WASM_NODE_NAME)},
                      {"wasm_base64", encode_wasm(wasm)}};
        for (const auto& [k, v] : extra_node_cfg.items()) node_cfg[k] = v;
        json def{{"schema_version", 1},
                 {"name", "main"},
                 {"channels",
                  json{{"out", json{{"reducer", "overwrite"}, {"initial", initial_val}}},
                       {"secret", json{{"reducer", "overwrite"}, {"initial", "untouched"}}}}},
                 {"nodes", json{{"work", std::move(node_cfg)}}},
                 {"edges", json::array({json{{"from", "__start__"}, {"to", "work"}},
                                        json{{"from", "work"}, {"to", "__end__"}}})},
                 {"conditional_edges", json::array()}};
        const auto bundle  = compiler.compile(ProgramSource::from_cpp_builder(
            "test:" + run_id, PROGRAM_SCHEMA_VERSION_V1, wasm_program_document(std::move(def))));
        const auto version = fixture.catalog->admit(
            bundle, ProgramAdmission{"tenant:runtime", fixture.profile, fixture.policy, {}});
        ProgramInvocation inv{json::object(), wasm_test_budget(), "t", {}};
        inv.requested_run_id = std::move(run_id);
        return fixture.runtime->start("tenant:runtime", version, std::move(inv)).wait();
    };

    // 1. Out-of-bounds memory load
    {
        const auto res = run_single(build_oob_memory_wasm(), json::object(), "trap-oob");
        EXPECT_EQ(res.status(), ProgramTerminalStatus::Failed);
        EXPECT_NE(failure_summary(res).find("memory_out_of_bounds"), std::string::npos);
    }

    // 2. Runaway memory.grow bounded by max_linear_memory_bytes (2 pages = 131072)
    {
        const auto res = run_single(
            build_memory_grow_trap_wasm(64),
            json{{"resource_limits", json{{"max_linear_memory_bytes", 2u * 65536u}}}},
            "trap-memgrow");
        EXPECT_EQ(res.status(), ProgramTerminalStatus::Failed);
        EXPECT_NE(failure_summary(res).find("memory_out_of_bounds"), std::string::npos);
    }

    // 3. Unbounded recursion -> stack_overflow
    {
        const auto res = run_single(
            build_stack_overflow_wasm(),
            json{{"resource_limits", json{{"max_stack_bytes", 8192u}}}}, "trap-stack");
        EXPECT_EQ(res.status(), ProgramTerminalStatus::Failed);
        EXPECT_NE(failure_summary(res).find("stack_overflow"), std::string::npos);
    }

    // 4. Divide by zero & unreachable -> guest_trap
    {
        const auto div0 = run_single(build_div_zero_wasm(), json::object(), "trap-div0");
        EXPECT_EQ(div0.status(), ProgramTerminalStatus::Failed);
        EXPECT_NE(failure_summary(div0).find("guest_trap"), std::string::npos);

        const auto unreach = run_single(build_unreachable_wasm(), json::object(), "trap-unreachable");
        EXPECT_EQ(unreach.status(), ProgramTerminalStatus::Failed);
        EXPECT_NE(failure_summary(unreach).find("guest_trap"), std::string::npos);
    }

    // 5. 32-bit pointer+len wraparound -> memory_out_of_bounds
    {
        const auto wrap = run_single(
            build_custom_return_slice_wasm(0xFFFF0000u, 0x20000u), json::object(), "trap-wrap");
        EXPECT_EQ(wrap.status(), ProgramTerminalStatus::Failed);
        EXPECT_NE(failure_summary(wrap).find("memory_out_of_bounds"), std::string::npos);
    }

    // 6. Output exceeding max_output_bytes -> output_too_large
    {
        const auto big_out = run_single(
            build_static_return_wasm(R"({"writes":{"out":"0123456789abcdef"}})"),
            json{{"resource_limits", json{{"max_output_bytes", 8u}}}}, "trap-big-out");
        EXPECT_EQ(big_out.status(), ProgramTerminalStatus::Failed);
        EXPECT_NE(failure_summary(big_out).find("output_too_large"), std::string::npos);
    }

    // 7. Input exceeding max_input_bytes -> input_too_large
    {
        const auto big_in = run_single(
            build_static_return_wasm(R"({"writes":{"out":"ok"}})"),
            json{{"resource_limits", json{{"max_input_bytes", 16u}}}}, "trap-big-in",
            std::string(100, 'x'));
        EXPECT_EQ(big_in.status(), ProgramTerminalStatus::Failed);
        EXPECT_NE(failure_summary(big_in).find("input_too_large"), std::string::npos);
    }

    // 8. Disallowed channel write outside `writes` allowlist -> disallowed_channel_write
    {
        const auto bad_write = run_single(
            build_static_return_wasm(R"({"writes":{"secret":"leaked"}})"),
            json{{"writes", json::array({"out"})}}, "trap-disallowed-write");
        EXPECT_EQ(bad_write.status(), ProgramTerminalStatus::Failed);
        EXPECT_NE(failure_summary(bad_write).find("disallowed_channel_write"), std::string::npos);
    }

    // 9. Clean recovery after all traps
    {
        const auto ok = run_single(build_static_return_wasm(R"({"writes":{"out":"healthy"}})"),
                                   json::object(), "post-traps-ok");
        ASSERT_EQ(ok.status(), ProgramTerminalStatus::Completed);
        EXPECT_EQ(channel_value(ok, "out"), "healthy");
        EXPECT_EQ(channel_value(ok, "secret"), "untouched");
    }
}

TEST(ProgramWasmNodesTest, CompileAndAdmissionRejectImportsStartSectionDigestMismatchAndTampering) {
    WasmAdmittedRuntime fixture;
    const ProgramCompiler compiler(fixture.registry, ProgramCompilerConfig{"program-runtime-test/v1"});

    auto compile_expect_code = [&](const json& node_cfg, std::string_view expected_code) {
        json def{{"schema_version", 1},
                 {"name", "main"},
                 {"channels", json{{"out", json{{"reducer", "overwrite"}, {"initial", ""}}}}},
                 {"nodes", json{{"work", node_cfg}}},
                 {"edges", json::array({json{{"from", "__start__"}, {"to", "work"}},
                                        json{{"from", "work"}, {"to", "__end__"}}})},
                 {"conditional_edges", json::array()}};
        try {
            (void)compiler.compile(ProgramSource::from_cpp_builder(
                "test:neg", PROGRAM_SCHEMA_VERSION_V1, wasm_program_document(def)));
            FAIL() << "Expected ProgramCompileError with code " << expected_code;
        } catch (const ProgramCompileError& err) {
            bool found = false;
            for (const auto& d : err.diagnostics()) {
                if (d.code == expected_code) found = true;
            }
            EXPECT_TRUE(found) << "Missing diagnostic code " << expected_code;
        }
    };

    // 1. WASI / ambient import rejected
    {
        WasmBuilder wb;
        wb.types   = {{{WasmBuilder::kI32}, {WasmBuilder::kI32}},
                      {{WasmBuilder::kI32, WasmBuilder::kI32}, {WasmBuilder::kI64}}};
        wb.imports = {{"wasi_snapshot_preview1", "proc_exit", 0x00, 0}};
        wb.funcs.push_back(WasmBuilder::FuncBody{0, {}, {0x41, 0x00}});
        wb.funcs.push_back(WasmBuilder::FuncBody{1, {}, pack_ptr_len_code(1024u, 2u)});
        wb.exports = {{"memory", 0x02, 0}, {"alloc", 0x00, 1}, {"run", 0x00, 2}};
        compile_expect_code(
            json{{"type", std::string(CORE_WASM_NODE_NAME)}, {"wasm_base64", encode_wasm(wb.build())}},
            "P_WASM_UNSUPPORTED_IMPORT");
    }

    // 2. Start section rejected
    {
        WasmBuilder wb;
        wb.types = {{{WasmBuilder::kI32}, {WasmBuilder::kI32}},
                    {{WasmBuilder::kI32, WasmBuilder::kI32}, {WasmBuilder::kI64}},
                    {{}, {}}};
        wb.globals = {{WasmBuilder::kI32, true, 4096}};
        wb.funcs.push_back(make_bump_alloc_body());
        wb.funcs.push_back(WasmBuilder::FuncBody{1, {}, pack_ptr_len_code(1024u, 2u)});
        wb.funcs.push_back(WasmBuilder::FuncBody{2, {}, {}});
        wb.start_func_idx = 2;
        wb.exports = {{"memory", 0x02, 0}, {"alloc", 0x00, 0}, {"run", 0x00, 1}};
        compile_expect_code(
            json{{"type", std::string(CORE_WASM_NODE_NAME)}, {"wasm_base64", encode_wasm(wb.build())}},
            "P_WASM_START_SECTION_FORBIDDEN");
    }

    // 3. Digest mismatch rejected
    {
        const auto valid = build_static_return_wasm(R"({"writes":{"out":"ok"}})");
        compile_expect_code(
            json{{"type", std::string(CORE_WASM_NODE_NAME)},
                 {"wasm_base64", encode_wasm(valid)},
                 {"wasm_sha256", digest('f')}},
            "P_WASM_DIGEST_MISMATCH");
    }

    // 4. Limit exceeded (initial memory > cap & requested fuel > cap)
    {
        WasmBuilder wb;
        wb.types = {{{WasmBuilder::kI32}, {WasmBuilder::kI32}},
                    {{WasmBuilder::kI32, WasmBuilder::kI32}, {WasmBuilder::kI64}}};
        wb.mem_init_pages = 4;  // 256 KiB
        wb.funcs.push_back(WasmBuilder::FuncBody{0, {}, {0x41, 0x00}});
        wb.funcs.push_back(WasmBuilder::FuncBody{1, {}, pack_ptr_len_code(1024u, 2u)});
        wb.exports = {{"memory", 0x02, 0}, {"alloc", 0x00, 0}, {"run", 0x00, 1}};
        compile_expect_code(
            json{{"type", std::string(CORE_WASM_NODE_NAME)},
                 {"wasm_base64", encode_wasm(wb.build())},
                 {"resource_limits", json{{"max_linear_memory_bytes", 65536u}}}},
            "P_WASM_LIMIT_EXCEEDED");

        const auto valid = build_static_return_wasm(R"({"writes":{"out":"ok"}})");
        compile_expect_code(
            json{{"type", std::string(CORE_WASM_NODE_NAME)},
                 {"wasm_base64", encode_wasm(valid)},
                 {"resource_limits", json{{"max_instruction_fuel", 999999999u}}}},
            "P_WASM_LIMIT_EXCEEDED");
    }

    // 5. Missing required export / invalid binary rejected
    {
        WasmBuilder wb;
        wb.types = {{{WasmBuilder::kI32, WasmBuilder::kI32}, {WasmBuilder::kI64}}};
        wb.funcs.push_back(WasmBuilder::FuncBody{0, {}, pack_ptr_len_code(1024u, 2u)});
        wb.exports = {{"memory", 0x02, 0}, {"run", 0x00, 0}};  // missing alloc
        compile_expect_code(
            json{{"type", std::string(CORE_WASM_NODE_NAME)}, {"wasm_base64", encode_wasm(wb.build())}},
            "P_WASM_INVALID_MODULE");
    }

    // 6. Tampered ProgramBundle sealed_wasm_artifacts rejected at parse & admit
    {
        const auto valid = build_static_return_wasm(R"({"writes":{"out":"ok"}})");
        json def{{"schema_version", 1},
                 {"name", "main"},
                 {"channels", json{{"out", json{{"reducer", "overwrite"}, {"initial", ""}}}}},
                 {"nodes",
                  json{{"work", json{{"type", std::string(CORE_WASM_NODE_NAME)},
                                     {"wasm_base64", encode_wasm(valid)}}}}},
                 {"edges", json::array({json{{"from", "__start__"}, {"to", "work"}},
                                        json{{"from", "work"}, {"to", "__end__"}}})},
                 {"conditional_edges", json::array()}};
        const auto bundle = compiler.compile(ProgramSource::from_cpp_builder(
            "test:tamper", PROGRAM_SCHEMA_VERSION_V1, wasm_program_document(def)));

        // Round-trip parse succeeds
        const auto parsed = ProgramBundle::parse(bundle.serialize_canonical());
        EXPECT_EQ(parsed.id(), bundle.id());
        EXPECT_EQ(parsed.sealed_wasm_artifacts(), bundle.sealed_wasm_artifacts());

        // Tampering serialized JSON fails ProgramBundle::parse id verification
        json tampered_json = json::parse(bundle.serialize_canonical());
        tampered_json["sealed_wasm_artifacts"][0]["wasm_sha256"] = digest('a');
        EXPECT_THROW(ProgramBundle::parse(tampered_json.dump()), std::invalid_argument);

        // Manually constructed bundle with mismatched sealed_wasm_artifacts fails ProgramCatalog::admit
        ProgramBundleData fake_data;
        fake_data.source_kind                   = bundle.source_kind();
        fake_data.source_hash                   = bundle.source_hash();
        fake_data.canonical_program_hash        = bundle.canonical_program_hash();
        fake_data.compiler_build_id             = bundle.compiler_build_id();
        fake_data.program_schema_version        = bundle.program_schema_version();
        fake_data.registry_snapshot_fingerprint = bundle.registry_snapshot_fingerprint();
        fake_data.module_dependency_merkle_root = bundle.module_dependency_merkle_root();
        fake_data.input_contract                = bundle.input_contract();
        fake_data.output_contract               = bundle.output_contract();
        fake_data.orchestration_plan            = bundle.orchestration_plan();
        fake_data.sealed_core_definitions       = bundle.sealed_core_definitions();
        fake_data.core_plan_identities          = bundle.core_plan_identities();
        fake_data.capability_effect_closure     = bundle.capability_effect_closure();
        fake_data.execution_guarantee           = bundle.execution_guarantee();
        fake_data.executable_registry_identities = bundle.executable_registry_identities();
        fake_data.declared_budget_requirements  = bundle.declared_budget_requirements();
        fake_data.sealed_wasm_artifacts         = bundle.sealed_wasm_artifacts();
        fake_data.sealed_wasm_artifacts[0].wasm_sha256 = digest('b');
        const ProgramBundle forged(std::move(fake_data));
        EXPECT_THROW(
            (void)fixture.catalog->admit(
                forged, ProgramAdmission{"tenant:runtime", fixture.profile, fixture.policy, {}}),
            ProgramAdmissionError);
    }

    // 7. Non-WASM bundles omit sealed_wasm_artifacts completely
    {
        json non_wasm_def{
            {"schema_version", 1},
            {"name", "main"},
            {"channels", json{{"out", json{{"reducer", "overwrite"}, {"initial", ""}}}}},
            {"nodes", json{{"echo", json{{"type", "echo"}}}}},
            {"edges", json::array({json{{"from", "__start__"}, {"to", "echo"}},
                                   json{{"from", "echo"}, {"to", "__end__"}}})},
            {"conditional_edges", json::array()}};
        RegistrySnapshotBuilder rb;
        rb.add_node(manifest(ExecutableKind::Node, "echo", 'e'),
                    [](const std::string& name, const json&, const NodeContext&) {
                        class Echo final : public GraphNode {
                        public:
                            explicit Echo(std::string n) : n_(std::move(n)) {}
                            asio::awaitable<NodeOutput> run(NodeInput) override {
                                co_return NodeOutput{};
                            }
                            std::string get_name() const override { return n_; }
                            std::string n_;
                        };
                        return std::make_unique<Echo>(name);
                    },
                    json{{"type", "object"}}, json::object());
        rb.add_reducer(manifest(ExecutableKind::Reducer, "overwrite", '2'),
                       [](const json&, const json& incoming) { return incoming; });
        const auto reg = std::move(rb).build();
        const ProgramCompiler non_wasm_compiler(reg, ProgramCompilerConfig{"test-nonwasm/v1"});
        const auto b = non_wasm_compiler.compile(ProgramSource::from_cpp_builder(
            "test:nonwasm", PROGRAM_SCHEMA_VERSION_V1, wasm_program_document(non_wasm_def)));
        EXPECT_TRUE(b.sealed_wasm_artifacts().empty());
        const auto encoded = json::parse(b.serialize_canonical());
        EXPECT_FALSE(encoded.contains("sealed_wasm_artifacts"));
    }
}

#if NEOGRAPH_BUILD_THREADS
TEST(ProgramWasmNodesTest, ConcurrentMultiThreadedWasmExecutionIsIsolated) {
    WasmAdmittedRuntime fixture(4);
    const auto wasm = build_byte_scanner_wasm(
        'A', R"({"writes":{"out":"has_A"}})", R"({"writes":{"out":"no_A"}})");
    json def{{"schema_version", 1},
             {"name", "main"},
             {"channels", json{{"tag", json{{"reducer", "overwrite"}, {"initial", "A"}}},
                               {"out", json{{"reducer", "overwrite"}, {"initial", ""}}}}},
             {"nodes", json{{"work", json{{"type", std::string(CORE_WASM_NODE_NAME)},
                                          {"wasm_base64", encode_wasm(wasm)}}}}},
             {"edges", json::array({json{{"from", "__start__"}, {"to", "work"}},
                                    json{{"from", "work"}, {"to", "__end__"}}})},
             {"conditional_edges", json::array()}};
    const auto version = fixture.admit_document(wasm_program_document(std::move(def)));

    constexpr int kThreads = 4;
    constexpr int kRunsPerThread = 6;
    std::vector<std::thread> threads;
    std::atomic<int>         successes{0};
    for (int t = 0; t < kThreads; ++t) {
        threads.emplace_back([&, t]() {
            for (int i = 0; i < kRunsPerThread; ++i) {
                ProgramInvocation inv{json::object(), wasm_test_budget(), "trace", {}};
                inv.requested_run_id = "mt-" + std::to_string(t) + "-" + std::to_string(i);
                const auto outcome =
                    fixture.runtime->start("tenant:runtime", version, std::move(inv)).wait();
                if (outcome.status() == ProgramTerminalStatus::Completed &&
                    channel_value(outcome, "out") == "has_A") {
                    ++successes;
                }
            }
        });
    }
    for (auto& th : threads) th.join();
    EXPECT_EQ(successes.load(), kThreads * kRunsPerThread);
}
#endif

#if defined(NEOGRAPH_PROGRAM_TESTS_HAVE_QUICKJS)
TEST(ProgramWasmNodesTest, QuickJsDefineWiresWasmNodeAndFourArgConditionalEdge) {
    WasmAdmittedRuntime fixture(1, {}, {}, {}, ExecutionGuarantee::Strict, true);
    const auto entry_wasm = build_static_return_wasm(R"({"writes":{"flag":"go_fast"}})");
    const auto fast_wasm  = build_static_return_wasm(R"({"writes":{"out":"fast_done"}})");
    const auto slow_wasm  = build_static_return_wasm(R"({"writes":{"out":"slow_done"}})");
    const auto cond_wasm =
        build_byte_scanner_wasm('f', R"({"route":"fast"})", R"({"route":"slow"})", "condition");

    const std::string js_source =
        "export function define() {\n"
        "  const g = ng.graph(\"main\");\n"
        "  g.channel(\"flag\", { reducer: \"overwrite\", initial: \"\" });\n"
        "  g.channel(\"out\", { reducer: \"overwrite\", initial: \"\" });\n"
        "  g.node(\"entry\", { type: \"core.wasm_node\", wasm_base64: \"" +
        encode_wasm(entry_wasm) + "\" });\n"
        "  g.node(\"fast\", { type: \"core.wasm_node\", wasm_base64: \"" +
        encode_wasm(fast_wasm) + "\" });\n"
        "  g.node(\"slow\", { type: \"core.wasm_node\", wasm_base64: \"" +
        encode_wasm(slow_wasm) + "\" });\n"
        "  g.entry(\"entry\");\n"
        "  g.conditionalEdge(\"entry\", \"core.wasm_condition\", { fast: \"fast\", slow: \"slow\" }, "
        "{ wasm_base64: \"" +
        encode_wasm(cond_wasm) + "\", reads: [\"flag\"] });\n"
        "  g.exit(\"fast\");\n"
        "  g.exit(\"slow\");\n"
        "  return g;\n"
        "}\n";

    const ProgramCompiler compiler(fixture.registry,
                                   ProgramCompilerConfig{"program-runtime-test/v1"});
    const auto            bundle = compiler.compile(
        ProgramSource::from_javascript("test:js-wasm", js_source), wasm_test_budget());
    ASSERT_EQ(bundle.sealed_wasm_artifacts().size(), 4u);
    const auto version = fixture.catalog->admit(
        bundle, ProgramAdmission{"tenant:runtime", fixture.profile, fixture.policy, {}});
    ProgramInvocation inv{json::object(), wasm_test_budget(), "trace-js", {}};
    inv.requested_run_id = "js-wasm-1";
    const auto outcome   = fixture.runtime->start("tenant:runtime", version, std::move(inv)).wait();
    ASSERT_EQ(outcome.status(), ProgramTerminalStatus::Completed);
    EXPECT_EQ(channel_value(outcome, "out"), "fast_done");
}

TEST(ProgramWasmNodesTest, ModuleResolutionPreservesSealedWasmArtifacts) {
    WasmAdmittedRuntime fixture(1, {}, {}, {}, ExecutionGuarantee::Strict, true);
    const auto          work_wasm = build_static_return_wasm(R"({"writes":{"out":"mod_ok"}})");

    const std::string helper_source = "export const OUT_CHANNEL = \"out\";\n";
    ProgramModuleData helper_data;
    helper_data.owner_scope            = "tenant:runtime";
    helper_data.coordinate             = ModuleCoordinate{"sealed", "wasm-helper", "1.0.0", ""};
    helper_data.attestation_id         = "attestation:sealed";
    helper_data.pure_javascript_source = helper_source;
    const auto helper                  = ProgramModule::create(std::move(helper_data));

    ModuleResolution resolution;
    resolution.root     = helper.coordinate();
    resolution.modules  = {helper};
    resolution.receipts = {{helper.coordinate().qualified_name(), helper.id()}};
    ASSERT_NO_THROW(validate_module_resolution(resolution));

    const auto source = ProgramSource::from_javascript(
        "test:js-wasm-mod",
        "import { OUT_CHANNEL } from \"" + helper.coordinate().qualified_name() + "\";\n"
        "export function define() {\n"
        "  const g = ng.graph(\"main\");\n"
        "  g.channel(OUT_CHANNEL, { reducer: \"overwrite\", initial: \"\" });\n"
        "  g.node(\"work\", { type: \"core.wasm_node\", wasm_base64: \"" +
            encode_wasm(work_wasm) + "\", writes: [OUT_CHANNEL] });\n"
        "  g.entry(\"work\");\n"
        "  g.exit(\"work\");\n"
        "  return g;\n"
        "}\n",
        resolution.imports(), {}, {{helper.coordinate().qualified_name(), helper.id(), helper_source}});

    const ProgramCompiler compiler(fixture.registry,
                                   ProgramCompilerConfig{"program-runtime-test/v1"});
    const auto            bundle = compiler.compile(source, resolution);
    ASSERT_EQ(bundle.sealed_wasm_artifacts().size(), 1u);
    EXPECT_EQ(bundle.sealed_wasm_artifacts()[0].target_path, "/nodes/work");

    PolicySnapshotBuilder pb;
    pb.id("runtime-policy-mod")
        .semantic_version("1.0.0")
        .owner_scope("tenant:runtime")
        .admission_profile(fixture.profile)
        .allow_module_digest(helper.id())
        .budget_ceiling(BudgetLimits{60000, 10000, 1000000, 4, 32, 100, 4, 4, 32})
        .minimum_execution_guarantee(ExecutionGuarantee::Strict);
    const auto policy = std::move(pb).build();

    auto module_store = std::make_shared<InMemoryModuleStore>();
    module_store->publish_sync(helper);
    CatalogConfig cat_cfg{fixture.store.shared(), fixture.registry, fixture.engines,
                          "program-runtime-test/v1"};
    cat_cfg.module_store = module_store;
    auto mod_catalog     = std::make_shared<ProgramCatalog>(std::move(cat_cfg));
    auto mod_runtime     = std::make_unique<ProgramRuntime>(
        RuntimeConfig{mod_catalog, fixture.checkpoints, {}, fixture.journal, 1});

    const auto version = mod_catalog->admit(
        bundle, ProgramAdmission{"tenant:runtime", fixture.profile, policy, resolution.receipts});
    ProgramInvocation inv{json::object(), wasm_test_budget(), "trace-js-mod", {}};
    inv.requested_run_id = "js-wasm-mod-1";
    const auto outcome   = mod_runtime->start("tenant:runtime", version, std::move(inv)).wait();
    ASSERT_EQ(outcome.status(), ProgramTerminalStatus::Completed) << failure_summary(outcome);
    EXPECT_EQ(channel_value(outcome, "out"), "mod_ok");
}
#endif

TEST(ProgramWasmNodesTest, CompilerWasmCeilingsEnforcedAtRuntimeAndAnnotationsPreserved) {
    WasmAdmittedRuntime fixture;

    // 1. Node compiled under strict ProgramCompilerConfig::wasm fuel ceiling (e.g., 5 instructions)
    //    must enforce that tight ceiling at runtime even though RegistrySnapshot allows 10M.
    const auto scanning_node = build_byte_scanner_wasm(
        '!', R"({"writes":{"out":"hit"}})", R"({"writes":{"out":"miss"}})");
    {
        ProgramCompilerConfig cfg{"program-runtime-test/v1"};
        cfg.wasm.max_instruction_fuel = 5u;
        const ProgramCompiler tight_compiler(fixture.registry, cfg);
        json                  def{
            {"schema_version", 1},
            {"name", "main"},
            {"channels", json{{"out", json{{"reducer", "overwrite"}, {"initial", ""}}}}},
            {"nodes",
             json{{"work", json{{"type", std::string(CORE_WASM_NODE_NAME)},
                                {"_comment", "regression test for annotation keys"},
                                {"x-studio-pos", json{{"x", 10}, {"y", 20}}},
                                {"wasm_base64", encode_wasm(scanning_node)}}}}},
            {"edges", json::array({json{{"from", "__start__"}, {"to", "work"}},
                                   json{{"from", "work"}, {"to", "__end__"}}})},
            {"conditional_edges", json::array()}};
        const auto bundle = tight_compiler.compile(ProgramSource::from_cpp_builder(
            "test:tight-node", PROGRAM_SCHEMA_VERSION_V1, wasm_program_document(def)));
        ASSERT_EQ(bundle.sealed_wasm_artifacts().size(), 1u);
        EXPECT_EQ(bundle.sealed_wasm_artifacts()[0].resource_limits.max_instruction_fuel, 5u);

        const auto version = fixture.catalog->admit(
            bundle, ProgramAdmission{"tenant:runtime", fixture.profile, fixture.policy, {}});
        ProgramInvocation inv{json::object(), wasm_test_budget(), "trace-tight-node", {}};
        inv.requested_run_id = "tight-node-1";
        const auto outcome   = fixture.runtime->start("tenant:runtime", version, std::move(inv)).wait();
        EXPECT_EQ(outcome.status(), ProgramTerminalStatus::Failed);
        EXPECT_NE(failure_summary(outcome).find("fuel_exhausted"), std::string::npos);
    }

    // 2. Condition compiled under strict ProgramCompilerConfig::wasm fuel ceiling also enforces it at runtime.
    //    Use a 2-instruction node (`alloc`: i32.const 3072; `run`: i64.const packed) so `entry` succeeds
    //    under fuel=5 while `core.wasm_condition` (byte scanner loop) exhausts fuel.
    const auto tiny_node = []() {
        WasmBuilder wb;
        wb.types = {{{WasmBuilder::kI32}, {WasmBuilder::kI32}},
                    {{WasmBuilder::kI32, WasmBuilder::kI32}, {WasmBuilder::kI64}}};
        wb.funcs.push_back(WasmBuilder::FuncBody{0, {}, {0x41, 0x80, 0x18}});  // i32.const 3072
        const std::string payload = R"({"writes":{"out":"ok"}})";
        wb.funcs.push_back(WasmBuilder::FuncBody{
            1, {}, pack_ptr_len_code(1024u, static_cast<std::uint32_t>(payload.size()))});
        wb.exports       = {{"memory", 0x02, 0}, {"alloc", 0x00, 0}, {"run", 0x00, 1}};
        wb.data_segments = {{1024u, payload}};
        return wb.build();
    }();
    const auto ok_node = build_static_return_wasm(R"({"writes":{"out":"ok"}})");
    const auto scanning_cond =
        build_byte_scanner_wasm('#', R"({"route":"yes"})", R"({"route":"no"})", "condition");
    {
        ProgramCompilerConfig cfg{"program-runtime-test/v1"};
        cfg.wasm.max_instruction_fuel = 5u;
        const ProgramCompiler tight_compiler(fixture.registry, cfg);
        json                  def{
            {"schema_version", 1},
            {"name", "main"},
            {"channels", json{{"out", json{{"reducer", "overwrite"}, {"initial", ""}}}}},
            {"nodes",
             json{{"entry", json{{"type", std::string(CORE_WASM_NODE_NAME)},
                                 {"_comment", "annotations allowed"},
                                 {"wasm_base64", encode_wasm(tiny_node)}}}}},
            {"edges", json::array({json{{"from", "__start__"}, {"to", "entry"}}})},
            {"conditional_edges",
             json::array({json{{"from", "entry"},
                               {"condition", std::string(CORE_WASM_CONDITION_NAME)},
                               {"config", json{{"wasm_base64", encode_wasm(scanning_cond)}}},
                               {"routes", json{{"yes", "__end__"}, {"no", "__end__"}}}}})}};
        const auto bundle = tight_compiler.compile(ProgramSource::from_cpp_builder(
            "test:tight-cond", PROGRAM_SCHEMA_VERSION_V1, wasm_program_document(def)));
        ASSERT_EQ(bundle.sealed_wasm_artifacts().size(), 2u);
        const auto version = fixture.catalog->admit(
            bundle, ProgramAdmission{"tenant:runtime", fixture.profile, fixture.policy, {}});
        ProgramInvocation inv{json::object(), wasm_test_budget(), "trace-tight-cond", {}};
        inv.requested_run_id = "tight-cond-1";
        const auto outcome   = fixture.runtime->start("tenant:runtime", version, std::move(inv)).wait();
        EXPECT_EQ(outcome.status(), ProgramTerminalStatus::Failed);
        EXPECT_NE(failure_summary(outcome).find("fuel_exhausted"), std::string::npos);
    }

    // 3. Annotation keys on core.wasm_node succeed when fuel is sufficient, and
    //    GraphCompiler::upgrade_to_latest preserves conditional edge `config`.
    {
        const ProgramCompiler normal_compiler(fixture.registry,
                                                ProgramCompilerConfig{"program-runtime-test/v1"});
        json def{{"schema_version", 1},
                 {"name", "main"},
                 {"channels", json{{"out", json{{"reducer", "overwrite"}, {"initial", ""}}}}},
                 {"nodes",
                  json{{"work", json{{"type", std::string(CORE_WASM_NODE_NAME)},
                                     {"_comment", "allowed comment"},
                                     {"x-custom", 123},
                                     {"wasm_base64", encode_wasm(ok_node)}}}}},
                 {"edges", json::array({json{{"from", "__start__"}, {"to", "work"}},
                                        json{{"from", "work"}, {"to", "__end__"}}})},
                 {"conditional_edges", json::array()}};
        const auto bundle = normal_compiler.compile(ProgramSource::from_cpp_builder(
            "test:annot-ok", PROGRAM_SCHEMA_VERSION_V1, wasm_program_document(def)));
        const auto version = fixture.catalog->admit(
            bundle, ProgramAdmission{"tenant:runtime", fixture.profile, fixture.policy, {}});
        ProgramInvocation inv{json::object(), wasm_test_budget(), "trace-annot", {}};
        inv.requested_run_id = "annot-1";
        const auto outcome   = fixture.runtime->start("tenant:runtime", version, std::move(inv)).wait();
        ASSERT_EQ(outcome.status(), ProgramTerminalStatus::Completed) << failure_summary(outcome);
        EXPECT_EQ(channel_value(outcome, "out"), "ok");

        json legacy_def{
            {"name", "legacy_upgrade"},
            {"conditional_edges",
             json::array({json{{"from", "entry"},
                               {"condition", std::string(CORE_WASM_CONDITION_NAME)},
                               {"config", json{{"wasm_base64", encode_wasm(scanning_cond)}}},
                               {"routes", json{{"yes", "__end__"}, {"no", "__end__"}}}}})}};
        const json upgraded = GraphCompiler::upgrade_to_latest(legacy_def);
        ASSERT_TRUE(upgraded["conditional_edges"][0].contains("config"));
        EXPECT_FALSE(upgraded["conditional_edges"][0].contains("x-upgraded-config"));
    }
}

#else

TEST(ProgramWasmNodesTest, FailsClosedWhenBuiltWithoutWamrRuntime) {
    EXPECT_FALSE(wasm_nodes_runtime_available());
    EXPECT_EQ(wasm_runtime_identity(), "disabled");

    WasmAdmittedRuntime fixture;
    const auto          wasm = build_static_return_wasm(R"({"writes":{"out":"ok"}})");
    json                def{
        {"schema_version", 1},
        {"name", "main"},
        {"channels", json{{"out", json{{"reducer", "overwrite"}, {"initial", ""}}}}},
        {"nodes", json{{"work", json{{"type", std::string(CORE_WASM_NODE_NAME)},
                                     {"wasm_base64", encode_wasm(wasm)}}}}},
        {"edges", json::array({json{{"from", "__start__"}, {"to", "work"}},
                               json{{"from", "work"}, {"to", "__end__"}}})},
        {"conditional_edges", json::array()}};
    const ProgramCompiler compiler(fixture.registry, ProgramCompilerConfig{"test-wasm-off/v1"});
    try {
        (void)compiler.compile(ProgramSource::from_cpp_builder(
            "test:wasm-off", PROGRAM_SCHEMA_VERSION_V1, wasm_program_document(def)));
        FAIL() << "Expected ProgramCompileError";
    } catch (const ProgramCompileError& err) {
        bool found = false;
        for (const auto& d : err.diagnostics()) {
            if (d.code == "P_WASM_RUNTIME_UNAVAILABLE") found = true;
        }
        EXPECT_TRUE(found);
    }
}

#endif

}  // namespace
