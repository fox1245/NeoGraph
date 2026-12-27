#include "program_expansion_fixture.h"

#include <neograph/program/native_plugin.h>
#include <neograph/program/program.h>

#include <gtest/gtest.h>

#include <cstdint>
#include <filesystem>
#include <future>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

namespace {

using neograph::NativePlugin;
using neograph::json;
using namespace neograph::graph;
using namespace neograph::program;
using namespace neograph::program_test;

#if defined(NEOGRAPH_PROGRAM_TESTS_HAVE_WASM_NODES) && defined(NEOGRAPH_TEST_NATIVE_PLUGIN_PATH)

class WasmBuilder {
public:
    struct FuncType {
        std::vector<std::uint8_t> params;
        std::vector<std::uint8_t> results;
    };

    struct ImportEntry {
        std::string   module_name;
        std::string   field_name;
        std::uint8_t  kind     = 0x00;  // func
        std::uint32_t type_idx = 0;
    };

    struct GlobalEntry {
        std::uint8_t valtype  = 0x7F;
        bool         is_mut   = true;
        std::int32_t init_i32 = 0;
    };

    struct ExportEntry {
        std::string   name;
        std::uint8_t  kind  = 0x00;
        std::uint32_t index = 0;
    };

    struct FuncBody {
        std::uint32_t             type_idx = 0;
        std::vector<std::uint8_t> local_i32_count_groups;
        std::vector<std::uint8_t> local_i64_count_groups;
        std::vector<std::uint8_t> code;
    };

    struct DataSeg {
        std::uint32_t offset = 0;
        std::string   bytes;
    };

    static constexpr std::uint8_t kI32 = 0x7F;
    static constexpr std::uint8_t kI64 = 0x7E;

    std::vector<FuncType>        types;
    std::vector<ImportEntry>     imports;
    std::uint32_t                mem_init_pages = 2;
    std::optional<std::uint32_t> mem_max_pages;
    bool                         has_memory = true;
    std::vector<GlobalEntry>     globals;
    std::vector<ExportEntry>     exports;
    std::vector<FuncBody>        funcs;
    std::vector<DataSeg>         data_segments;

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
                sec.push_back(0x41);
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

        if (!funcs.empty()) {
            std::vector<std::uint8_t> sec;
            push_uleb(sec, static_cast<std::uint32_t>(funcs.size()));
            for (const auto& f : funcs) {
                std::vector<std::uint8_t> body;
                const std::uint32_t       groups =
                    static_cast<std::uint32_t>(f.local_i32_count_groups.size() +
                                               f.local_i64_count_groups.size());
                push_uleb(body, groups);
                for (const auto cnt : f.local_i32_count_groups) {
                    push_uleb(body, cnt);
                    body.push_back(kI32);
                }
                for (const auto cnt : f.local_i64_count_groups) {
                    push_uleb(body, cnt);
                    body.push_back(kI64);
                }
                body.insert(body.end(), f.code.begin(), f.code.end());
                body.push_back(0x0B);
                push_uleb(sec, static_cast<std::uint32_t>(body.size()));
                sec.insert(sec.end(), body.begin(), body.end());
            }
            emit_section(out, 10, sec);
        }

        if (!data_segments.empty()) {
            std::vector<std::uint8_t> sec;
            push_uleb(sec, static_cast<std::uint32_t>(data_segments.size()));
            for (const auto& d : data_segments) {
                sec.push_back(0x00);
                sec.push_back(0x41);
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

void push_i32(std::vector<std::uint8_t>& c, std::int32_t v) {
    c.push_back(0x41);
    WasmBuilder::push_sleb32(c, v);
}

void push_i64(std::vector<std::uint8_t>& c, std::int64_t v) {
    c.push_back(0x42);
    WasmBuilder::push_sleb64(c, v);
}

void push_call(std::vector<std::uint8_t>& c, std::uint32_t fn_idx) {
    c.push_back(0x10);
    WasmBuilder::push_uleb(c, fn_idx);
}

void push_lget(std::vector<std::uint8_t>& c, std::uint32_t idx) {
    c.push_back(0x20);
    WasmBuilder::push_uleb(c, idx);
}

void push_lset(std::vector<std::uint8_t>& c, std::uint32_t idx) {
    c.push_back(0x21);
    WasmBuilder::push_uleb(c, idx);
}

void push_ltee(std::vector<std::uint8_t>& c, std::uint32_t idx) {
    c.push_back(0x22);
    WasmBuilder::push_uleb(c, idx);
}

// Emits `return ((i64(ptr) << 32) | i64(len))`.
void emit_pack_return_dyn(std::vector<std::uint8_t>& c,
                          std::uint32_t              ptr_local,
                          std::uint32_t              len_local) {
    push_lget(c, ptr_local);
    c.push_back(0xAD);  // i64.extend_i32_u
    push_i64(c, 32);
    c.push_back(0x86);  // i64.shl
    push_lget(c, len_local);
    c.push_back(0xAD);  // i64.extend_i32_u
    c.push_back(0x84);  // i64.or
    c.push_back(0x0F);  // return
}

// Emits memcpy from `src` local/const expression using a helper function OR inline loop using 2 locals.
void emit_memcpy_inline(std::vector<std::uint8_t>& c,
                        std::uint32_t              dst_local,
                        std::uint32_t              src_local,
                        std::uint32_t              len_local,
                        std::uint32_t              idx_local) {
    push_i32(c, 0);
    push_lset(c, idx_local);
    c.insert(c.end(), {0x02, 0x40, 0x03, 0x40});  // block { loop {
    push_lget(c, idx_local);
    push_lget(c, len_local);
    c.insert(c.end(), {0x4E, 0x0D, 0x01});  // i32.ge_u; br_if 1
    push_lget(c, dst_local);
    push_lget(c, idx_local);
    c.push_back(0x6A);  // i32.add
    push_lget(c, src_local);
    push_lget(c, idx_local);
    c.insert(c.end(), {0x6A, 0x2D, 0x00, 0x00});  // i32.add; i32.load8_u
    c.insert(c.end(), {0x3A, 0x00, 0x00});        // i32.store8
    push_lget(c, idx_local);
    push_i32(c, 1);
    c.insert(c.end(), {0x6A, 0x21});
    WasmBuilder::push_uleb(c, idx_local);
    c.insert(c.end(), {0x0C, 0x00, 0x0B, 0x0B});  // br 0; end loop; end block
}

// Scans `[buf_ptr, buf_ptr + buf_len)` for `"dle":` (`0x22656C64` little-endian + ':'),
// parses ASCII digits into `out_handle_i64`, and stores `out_dstart` / `out_dlen`.
void emit_parse_handle_digits(std::vector<std::uint8_t>& c,
                              std::uint32_t              buf_ptr_local,
                              std::uint32_t              buf_len_local,
                              std::uint32_t              i_local,
                              std::uint32_t              dstart_local,
                              std::uint32_t              dlen_local,
                              std::uint32_t              tmp_local,
                              std::uint32_t              handle_i64_local) {
    push_i32(c, 0);
    push_lset(c, i_local);
    push_i32(c, 0);
    push_lset(c, dstart_local);
    push_i32(c, 0);
    push_lset(c, dlen_local);
    push_i64(c, 0);
    push_lset(c, handle_i64_local);

    c.insert(c.end(), {0x02, 0x40, 0x03, 0x40});  // block $found { loop {
    push_lget(c, i_local);
    push_i32(c, 5);
    c.push_back(0x6A);
    push_lget(c, buf_len_local);
    c.insert(c.end(), {0x4E, 0x0D, 0x01});  // i+5 >= buf_len -> br 1

    // if (i32.load(buf_ptr + i) == 0x22656C64 /* "dle\" */ && load8(buf_ptr + i + 4) == ':')
    push_lget(c, buf_ptr_local);
    push_lget(c, i_local);
    c.insert(c.end(), {0x6A, 0x28, 0x00, 0x00});  // i32.load
    push_i32(c, static_cast<std::int32_t>(0x22656C64u));
    c.push_back(0x46);  // i32.eq
    c.insert(c.end(), {0x04, 0x40});  // if
    push_lget(c, buf_ptr_local);
    push_lget(c, i_local);
    push_i32(c, 4);
    c.insert(c.end(), {0x6A, 0x6A, 0x2D, 0x00, 0x00});  // load8(buf + i + 4)
    push_i32(c, ':');
    c.insert(c.end(), {0x46, 0x04, 0x40});  // eq; if
    push_lget(c, buf_ptr_local);
    push_lget(c, i_local);
    c.push_back(0x6A);
    push_i32(c, 5);
    c.push_back(0x6A);
    push_lset(c, dstart_local);
    c.insert(c.end(), {0x0C, 0x03});  // br $found (depth: if2=0, if1=1, loop=2, block=3)
    c.insert(c.end(), {0x0B, 0x0B});  // end if; end if

    push_lget(c, i_local);
    push_i32(c, 1);
    c.push_back(0x6A);
    push_lset(c, i_local);
    c.insert(c.end(), {0x0C, 0x00, 0x0B, 0x0B});  // br loop; end loop; end block

    // Parse digits starting at dstart_local
    push_i32(c, 0);
    push_lset(c, dlen_local);
    c.insert(c.end(), {0x02, 0x40, 0x03, 0x40});  // block { loop {
    push_lget(c, dstart_local);
    c.push_back(0x45);  // i32.eqz -> br 1
    c.insert(c.end(), {0x0D, 0x01});
    push_lget(c, dstart_local);
    push_lget(c, dlen_local);
    c.push_back(0x6A);
    push_lget(c, buf_ptr_local);
    push_lget(c, buf_len_local);
    c.push_back(0x6A);
    c.insert(c.end(), {0x4E, 0x0D, 0x01});  // ptr >= end -> br 1

    push_lget(c, dstart_local);
    push_lget(c, dlen_local);
    c.insert(c.end(), {0x6A, 0x2D, 0x00, 0x00});
    push_ltee(c, tmp_local);
    push_i32(c, '0');
    c.push_back(0x49);  // lt_u -> br_if 1
    c.insert(c.end(), {0x0D, 0x01});
    push_lget(c, tmp_local);
    push_i32(c, '9');
    c.push_back(0x4B);  // gt_u -> br_if 1
    c.insert(c.end(), {0x0D, 0x01});

    push_lget(c, handle_i64_local);
    push_i64(c, 10);
    c.push_back(0x7E);  // i64.mul
    push_lget(c, tmp_local);
    push_i32(c, '0');
    c.push_back(0x6B);  // i32.sub
    c.push_back(0xAD);  // i64.extend_i32_u
    c.push_back(0x7C);  // i64.add
    push_lset(c, handle_i64_local);

    push_lget(c, dlen_local);
    push_i32(c, 1);
    c.push_back(0x6A);
    push_lset(c, dlen_local);
    c.insert(c.end(), {0x0C, 0x00, 0x0B, 0x0B});
}

WasmBuilder::FuncBody make_bump_alloc_body(std::uint32_t type_idx = 0) {
    WasmBuilder::FuncBody b;
    b.type_idx               = type_idx;  // (i32) -> i32
    b.local_i32_count_groups = {1};       // local 1 = ptr
    b.code                   = {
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

// Builds a WASM node that invokes one `neograph_host.invoke_op` call and wraps the JSON response
// into `{"writes":{"<out_channel>":<resp_json>}}` (or `{"writes":{"<out_channel>":{"rc":-<n>}}}`).
std::vector<std::uint8_t> build_invoke_op_writer_wasm(std::string_view cap_name,
                                                      std::string_view op_name,
                                                      std::string_view args_json,
                                                      std::string_view out_channel,
                                                      std::uint32_t    out_cap = 2048) {
    WasmBuilder wb;
    // type 0: (i32) -> i32 [alloc]
    // type 1: (i32, i32) -> i64 [run]
    // type 2: (i32 x 8) -> i32 [invoke_op]
    wb.types = {{{WasmBuilder::kI32}, {WasmBuilder::kI32}},
                {{WasmBuilder::kI32, WasmBuilder::kI32}, {WasmBuilder::kI64}},
                {{WasmBuilder::kI32, WasmBuilder::kI32, WasmBuilder::kI32, WasmBuilder::kI32,
                  WasmBuilder::kI32, WasmBuilder::kI32, WasmBuilder::kI32, WasmBuilder::kI32},
                 {WasmBuilder::kI32}}};
    wb.imports = {{"neograph_host", "invoke_op", 0x00, 2}};  // fn 0
    wb.globals = {{WasmBuilder::kI32, true, 16384}};
    wb.funcs.push_back(make_bump_alloc_body(0));  // fn 1

    const std::string prefix     = "{\"writes\":{\"" + std::string(out_channel) + "\":";
    const std::string err_prefix = "{\"writes\":{\"" + std::string(out_channel) + "\":{\"rc\":-";

    // Static segments:
    // 256: cap_name, 512: op_name, 768: args_json, 2048: prefix, 2304: err_prefix
    // Output assembly buffer at 4096, raw op response at 4096 + prefix.size() (or 8192 for rc < 0).
    const std::uint32_t cap_ptr    = 256;
    const std::uint32_t op_ptr     = 512;
    const std::uint32_t args_ptr   = 768;
    const std::uint32_t pref_ptr   = 2048;
    const std::uint32_t epref_ptr  = 2304;
    const std::uint32_t out_buf    = 4096;
    const std::uint32_t resp_ptr   = out_buf + static_cast<std::uint32_t>(prefix.size());

    WasmBuilder::FuncBody run;
    run.type_idx               = 1;
    run.local_i32_count_groups = {5};  // local 2=rc, 3=dst, 4=src, 5=len, 6=idx
    auto& c                    = run.code;

    // rc = invoke_op(cap, op, args, resp_ptr, out_cap)
    push_i32(c, cap_ptr);
    push_i32(c, static_cast<std::int32_t>(cap_name.size()));
    push_i32(c, op_ptr);
    push_i32(c, static_cast<std::int32_t>(op_name.size()));
    push_i32(c, args_ptr);
    push_i32(c, static_cast<std::int32_t>(args_json.size()));
    push_i32(c, resp_ptr);
    push_i32(c, static_cast<std::int32_t>(out_cap));
    push_call(c, 0);
    push_lset(c, 2);

    // if (rc >= 0) write prefix + resp + "}}"
    push_lget(c, 2);
    push_i32(c, 0);
    c.push_back(0x4E);  // i32.ge_s
    c.insert(c.end(), {0x04, 0x40});
    push_i32(c, out_buf);
    push_lset(c, 3);
    push_i32(c, pref_ptr);
    push_lset(c, 4);
    push_i32(c, static_cast<std::int32_t>(prefix.size()));
    push_lset(c, 5);
    emit_memcpy_inline(c, 3, 4, 5, 6);
    // write "}}" after resp_ptr + rc
    push_lget(c, 2);
    push_i32(c, resp_ptr);
    c.push_back(0x6A);
    push_i32(c, '}');
    c.insert(c.end(), {0x3A, 0x00, 0x00});
    push_lget(c, 2);
    push_i32(c, resp_ptr + 1);
    c.push_back(0x6A);
    push_i32(c, '}');
    c.insert(c.end(), {0x3A, 0x00, 0x00});

    push_i32(c, out_buf);
    push_lset(c, 3);
    push_lget(c, 2);
    push_i32(c, static_cast<std::int32_t>(prefix.size() + 2));
    c.push_back(0x6A);
    push_lset(c, 5);
    emit_pack_return_dyn(c, 3, 5);
    c.push_back(0x0B);  // end if

    // Negative rc branch: encode single digit ('0' - rc), write "}}}"
    push_i32(c, 8192);
    push_lset(c, 3);
    push_i32(c, epref_ptr);
    push_lset(c, 4);
    push_i32(c, static_cast<std::int32_t>(err_prefix.size()));
    push_lset(c, 5);
    emit_memcpy_inline(c, 3, 4, 5, 6);
    push_i32(c, 8192 + static_cast<std::int32_t>(err_prefix.size()));
    push_i32(c, '0');
    push_lget(c, 2);
    c.push_back(0x6B);  // '0' - rc
    c.insert(c.end(), {0x3A, 0x00, 0x00});
    for (int k = 0; k < 3; ++k) {
        push_i32(c, 8192 + static_cast<std::int32_t>(err_prefix.size()) + 1 + k);
        push_i32(c, '}');
        c.insert(c.end(), {0x3A, 0x00, 0x00});
    }
    push_i32(c, 8192);
    push_lset(c, 3);
    push_i32(c, static_cast<std::int32_t>(err_prefix.size() + 4));
    push_lset(c, 5);
    emit_pack_return_dyn(c, 3, 5);

    wb.funcs.push_back(std::move(run));  // fn 2
    wb.exports = {{"memory", 0x02, 0}, {"alloc", 0x00, 1}, {"run", 0x00, 2}};
    wb.data_segments = {
        {cap_ptr, std::string(cap_name)},
        {op_ptr, std::string(op_name)},
        {args_ptr, std::string(args_json)},
        {pref_ptr, prefix},
        {epref_ptr, err_prefix},
    };
    return wb.build();
}

// Consumer node: parses `"handle"` from input_json, calls:
//   1. `artifact_info(h, 4096, 2048)` -> info_len
//   2. `artifact_read_slice(h, 0, 6144, 16)` -> slice_len
//   3. `invoke_op("vision.imgproc", "threshold_count", {"handle":<digits>,"threshold":200}, 8192, 1024)` -> th_len
//   4. `artifact_release(h)` -> rel_rc
// Emits: `{"writes":{"info":<info_json>,"slice_first_byte":<0-9 single digit or ->,"threshold":<th_json>,"released":<0|1>}}`
std::vector<std::uint8_t> build_zero_copy_consumer_wasm() {
    WasmBuilder wb;
    wb.types = {
        {{WasmBuilder::kI32}, {WasmBuilder::kI32}},                              // 0: alloc
        {{WasmBuilder::kI32, WasmBuilder::kI32}, {WasmBuilder::kI64}},          // 1: run
        {{WasmBuilder::kI64, WasmBuilder::kI32, WasmBuilder::kI32}, {WasmBuilder::kI32}},  // 2: info
        {{WasmBuilder::kI64, WasmBuilder::kI64, WasmBuilder::kI32, WasmBuilder::kI32},
         {WasmBuilder::kI32}},                                                  // 3: read_slice
        {{WasmBuilder::kI64}, {WasmBuilder::kI32}},                              // 4: release
        {{WasmBuilder::kI32, WasmBuilder::kI32, WasmBuilder::kI32, WasmBuilder::kI32,
          WasmBuilder::kI32, WasmBuilder::kI32, WasmBuilder::kI32, WasmBuilder::kI32},
         {WasmBuilder::kI32}},                                                  // 5: invoke_op
    };
    wb.imports = {
        {"neograph_host", "artifact_info", 0x00, 2},        // fn 0
        {"neograph_host", "artifact_read_slice", 0x00, 3},  // fn 1
        {"neograph_host", "artifact_release", 0x00, 4},     // fn 2
        {"neograph_host", "invoke_op", 0x00, 5},            // fn 3
    };
    wb.globals = {{WasmBuilder::kI32, true, 32768}};
    wb.funcs.push_back(make_bump_alloc_body(0));  // fn 4

    const std::string cap_str  = "vision.imgproc";
    const std::string op_str   = "threshold_count";
    const std::string a_pref   = "{\"handle\":";
    const std::string a_suff   = ",\"threshold\":200}";
    const std::string w1       = "{\"writes\":{\"info\":";
    const std::string w2       = ",\"slice_match\":";
    const std::string w3       = ",\"threshold\":";
    const std::string w4       = ",\"released\":";
    const std::string w5       = "}}";

    WasmBuilder::FuncBody run;
    run.type_idx = 1;
    // i32 locals:
    //  2=i, 3=dstart, 4=dlen, 5=tmp, 6=info_len, 7=slice_len, 8=th_len, 9=rel_rc,
    //  10=dst, 11=src, 12=len, 13=idx, 14=cursor
    // i64 locals: 15=handle
    run.local_i32_count_groups = {13};
    run.local_i64_count_groups = {1};
    auto& c                    = run.code;

    emit_parse_handle_digits(c, 0, 1, 2, 3, 4, 5, 15);

    // 1. info_len = artifact_info(h, 4096, 2048)
    push_lget(c, 15);
    push_i32(c, 4096);
    push_i32(c, 2048);
    push_call(c, 0);
    push_lset(c, 6);

    // 2. slice_len = artifact_read_slice(h, 0, 6144, 16)
    push_lget(c, 15);
    push_i64(c, 0);
    push_i32(c, 6144);
    push_i32(c, 16);
    push_call(c, 1);
    push_lset(c, 7);

    // 3. Build threshold_count args at 7000: a_pref + digits + a_suff
    push_i32(c, 7000);
    push_lset(c, 10);
    push_i32(c, 300);
    push_lset(c, 11);
    push_i32(c, static_cast<std::int32_t>(a_pref.size()));
    push_lset(c, 12);
    emit_memcpy_inline(c, 10, 11, 12, 13);

    push_i32(c, 7000 + static_cast<std::int32_t>(a_pref.size()));
    push_lset(c, 10);
    push_lget(c, 3);
    push_lset(c, 11);
    push_lget(c, 4);
    push_lset(c, 12);
    emit_memcpy_inline(c, 10, 11, 12, 13);

    push_i32(c, 7000 + static_cast<std::int32_t>(a_pref.size()));
    push_lget(c, 4);
    c.push_back(0x6A);
    push_lset(c, 10);
    push_i32(c, 350);
    push_lset(c, 11);
    push_i32(c, static_cast<std::int32_t>(a_suff.size()));
    push_lset(c, 12);
    emit_memcpy_inline(c, 10, 11, 12, 13);

    // th_len = invoke_op(cap, op, args=7000, args_len=a_pref+dlen+a_suff, 8192, 1024)
    push_i32(c, 200);
    push_i32(c, static_cast<std::int32_t>(cap_str.size()));
    push_i32(c, 250);
    push_i32(c, static_cast<std::int32_t>(op_str.size()));
    push_i32(c, 7000);
    push_i32(c, static_cast<std::int32_t>(a_pref.size() + a_suff.size()));
    push_lget(c, 4);
    c.push_back(0x6A);
    push_i32(c, 8192);
    push_i32(c, 1024);
    push_call(c, 3);
    push_lset(c, 8);

    // 4. rel_rc = artifact_release(h)
    push_lget(c, 15);
    push_call(c, 2);
    push_lset(c, 9);

    // Assemble final output JSON at 10000 using cursor (local 14)
    const auto append_span = [&](std::int32_t src_expr_const, std::uint32_t len_val) {
        push_lget(c, 14);
        push_lset(c, 10);
        push_i32(c, src_expr_const);
        push_lset(c, 11);
        push_i32(c, static_cast<std::int32_t>(len_val));
        push_lset(c, 12);
        emit_memcpy_inline(c, 10, 11, 12, 13);
        push_lget(c, 14);
        push_i32(c, static_cast<std::int32_t>(len_val));
        c.push_back(0x6A);
        push_lset(c, 14);
    };
    const auto append_dyn = [&](std::int32_t src_addr, std::uint32_t len_local) {
        push_lget(c, 14);
        push_lset(c, 10);
        push_i32(c, src_addr);
        push_lset(c, 11);
        push_lget(c, len_local);
        push_lset(c, 12);
        emit_memcpy_inline(c, 10, 11, 12, 13);
        push_lget(c, 14);
        push_lget(c, len_local);
        c.push_back(0x6A);
        push_lset(c, 14);
    };

    push_i32(c, 10000);
    push_lset(c, 14);
    append_span(400, static_cast<std::uint32_t>(w1.size()));
    append_dyn(4096, 6);
    append_span(450, static_cast<std::uint32_t>(w2.size()));
    // check slice_len == 16 && mem[6144] == 10 (seed=10) -> '1' or '0'
    push_lget(c, 14);
    push_lget(c, 7);
    push_i32(c, 16);
    c.push_back(0x46);
    push_i32(c, 6144);
    c.insert(c.end(), {0x2D, 0x00, 0x00});
    push_i32(c, 10);
    c.push_back(0x46);
    c.push_back(0x71);  // i32.and
    push_i32(c, '0');
    c.push_back(0x6A);
    c.insert(c.end(), {0x3A, 0x00, 0x00});
    push_lget(c, 14);
    push_i32(c, 1);
    c.push_back(0x6A);
    push_lset(c, 14);

    append_span(500, static_cast<std::uint32_t>(w3.size()));
    append_dyn(8192, 8);
    append_span(550, static_cast<std::uint32_t>(w4.size()));
    // released == (rel_rc == 0) -> '1' or '0'
    push_lget(c, 14);
    push_lget(c, 9);
    c.push_back(0x45);  // i32.eqz
    push_i32(c, '0');
    c.push_back(0x6A);
    c.insert(c.end(), {0x3A, 0x00, 0x00});
    push_lget(c, 14);
    push_i32(c, 1);
    c.push_back(0x6A);
    push_lset(c, 14);

    append_span(600, static_cast<std::uint32_t>(w5.size()));

    push_i32(c, 10000);
    push_lset(c, 10);
    push_lget(c, 14);
    push_i32(c, 10000);
    c.push_back(0x6B);
    push_lset(c, 12);
    emit_pack_return_dyn(c, 10, 12);

    wb.funcs.push_back(std::move(run));  // fn 5
    wb.exports       = {{"memory", 0x02, 0}, {"alloc", 0x00, 4}, {"run", 0x00, 5}};
    wb.data_segments = {
        {200, cap_str},
        {250, op_str},
        {300, a_pref},
        {350, a_suff},
        {400, w1},
        {450, w2},
        {500, w3},
        {550, w4},
        {600, w5},
    };
    return wb.build();
}

// Condition WASM: extracts `"dle":` handle, calls `artifact_info`, returns "big" if byte_length >= 512 else "small".
// Checks byte_length in info_json by finding `"gth":` and checking ASCII digit length >= 3 with first >= '5' or length >= 4;
// for simplicity in test, scans info_json for `"width":32` -> returns "wide", else "narrow".
std::vector<std::uint8_t> build_condition_width_router_wasm() {
    WasmBuilder wb;
    wb.types = {
        {{WasmBuilder::kI32}, {WasmBuilder::kI32}},                              // 0: alloc
        {{WasmBuilder::kI32, WasmBuilder::kI32}, {WasmBuilder::kI64}},          // 1: condition
        {{WasmBuilder::kI64, WasmBuilder::kI32, WasmBuilder::kI32}, {WasmBuilder::kI32}},  // 2: info
    };
    wb.imports = {{"neograph_host", "artifact_info", 0x00, 2}};  // fn 0
    wb.globals = {{WasmBuilder::kI32, true, 16384}};
    wb.funcs.push_back(make_bump_alloc_body(0));  // fn 1

    WasmBuilder::FuncBody cond;
    cond.type_idx               = 1;
    cond.local_i32_count_groups = {7};  // 2=i, 3=ds, 4=dl, 5=tmp, 6=info_len, 7=ptr, 8=len
    cond.local_i64_count_groups = {1};  // 9=handle
    auto& c                     = cond.code;

    emit_parse_handle_digits(c, 0, 1, 2, 3, 4, 5, 9);
    push_lget(c, 9);
    push_i32(c, 4096);
    push_i32(c, 2048);
    push_call(c, 0);
    push_lset(c, 6);

    // Search [4096, 4096 + info_len) for ":32" (`0x32333A` inside 4 bytes) -> check i32.load == 0x2C32333A or ",}"
    // Specifically check 3 bytes ':' '3' '2'
    push_i32(c, 0);
    push_lset(c, 2);
    c.insert(c.end(), {0x02, 0x40, 0x03, 0x40});
    push_lget(c, 2);
    push_i32(c, 3);
    c.push_back(0x6A);
    push_lget(c, 6);
    c.insert(c.end(), {0x4E, 0x0D, 0x01});

    push_i32(c, 4096);
    push_lget(c, 2);
    c.insert(c.end(), {0x6A, 0x2D, 0x00, 0x00});
    push_i32(c, ':');
    c.push_back(0x46);
    push_i32(c, 4097);
    push_lget(c, 2);
    c.insert(c.end(), {0x6A, 0x2D, 0x00, 0x00});
    push_i32(c, '3');
    c.push_back(0x46);
    c.push_back(0x71);
    push_i32(c, 4098);
    push_lget(c, 2);
    c.insert(c.end(), {0x6A, 0x2D, 0x00, 0x00});
    push_i32(c, '2');
    c.push_back(0x46);
    c.push_back(0x71);
    c.insert(c.end(), {0x04, 0x40});
    const std::string wide_json   = R"({"route":"wide"})";
    const std::string narrow_json = R"({"route":"narrow"})";

    push_i32(c, 512);
    push_lset(c, 7);
    push_i32(c, static_cast<std::int32_t>(wide_json.size()));
    push_lset(c, 8);
    emit_pack_return_dyn(c, 7, 8);
    c.push_back(0x0B);

    push_i32(c, 1);
    push_lget(c, 2);
    c.push_back(0x6A);
    push_lset(c, 2);
    c.insert(c.end(), {0x0C, 0x00, 0x0B, 0x0B});

    push_i32(c, 600);
    push_lset(c, 7);
    push_i32(c, static_cast<std::int32_t>(narrow_json.size()));
    push_lset(c, 8);
    emit_pack_return_dyn(c, 7, 8);

    wb.funcs.push_back(std::move(cond));  // fn 2
    wb.exports       = {{"memory", 0x02, 0}, {"alloc", 0x00, 1}, {"condition", 0x00, 2}};
    wb.data_segments = {{512, wide_json}, {600, narrow_json}};
    return wb.build();
}

// Device tensor consumer: calls `artifact_info`, attempts `artifact_read_slice` (expects -3),
// then calls `invoke_op("vision.imgproc", "sum_device_tensor", {"handle":<digits>})`.
std::vector<std::uint8_t> build_device_tensor_consumer_wasm() {
    WasmBuilder wb;
    wb.types = {
        {{WasmBuilder::kI32}, {WasmBuilder::kI32}},
        {{WasmBuilder::kI32, WasmBuilder::kI32}, {WasmBuilder::kI64}},
        {{WasmBuilder::kI64, WasmBuilder::kI32, WasmBuilder::kI32}, {WasmBuilder::kI32}},
        {{WasmBuilder::kI64, WasmBuilder::kI64, WasmBuilder::kI32, WasmBuilder::kI32},
         {WasmBuilder::kI32}},
        {{WasmBuilder::kI32, WasmBuilder::kI32, WasmBuilder::kI32, WasmBuilder::kI32,
          WasmBuilder::kI32, WasmBuilder::kI32, WasmBuilder::kI32, WasmBuilder::kI32},
         {WasmBuilder::kI32}},
    };
    wb.imports = {
        {"neograph_host", "artifact_info", 0x00, 2},        // fn 0
        {"neograph_host", "artifact_read_slice", 0x00, 3},  // fn 1
        {"neograph_host", "invoke_op", 0x00, 4},            // fn 2
    };
    wb.globals = {{WasmBuilder::kI32, true, 32768}};
    wb.funcs.push_back(make_bump_alloc_body(0));  // fn 3

    const std::string cap_str = "vision.imgproc";
    const std::string op_str  = "sum_device_tensor";
    const std::string a_pref  = "{\"handle\":";
    const std::string w1      = "{\"writes\":{\"info\":";
    const std::string w2      = ",\"read_denied\":";
    const std::string w3      = ",\"sum\":";
    const std::string w4      = "}}";

    WasmBuilder::FuncBody run;
    run.type_idx               = 1;
    run.local_i32_count_groups = {12};  // 2..13
    run.local_i64_count_groups = {1};   // 14=handle
    auto& c                    = run.code;

    emit_parse_handle_digits(c, 0, 1, 2, 3, 4, 5, 14);

    // 1. info
    push_lget(c, 14);
    push_i32(c, 4096);
    push_i32(c, 2048);
    push_call(c, 0);
    push_lset(c, 6);

    // 2. read_slice -> expect -3
    push_lget(c, 14);
    push_i64(c, 0);
    push_i32(c, 6144);
    push_i32(c, 4);
    push_call(c, 1);
    push_lset(c, 7);

    // 3. Build {"handle":<digits>} at 7000
    push_i32(c, 7000);
    push_lset(c, 9);
    push_i32(c, 300);
    push_lset(c, 10);
    push_i32(c, static_cast<std::int32_t>(a_pref.size()));
    push_lset(c, 11);
    emit_memcpy_inline(c, 9, 10, 11, 12);

    push_i32(c, 7000 + static_cast<std::int32_t>(a_pref.size()));
    push_lset(c, 9);
    push_lget(c, 3);
    push_lset(c, 10);
    push_lget(c, 4);
    push_lset(c, 11);
    emit_memcpy_inline(c, 9, 10, 11, 12);

    push_i32(c, 7000 + static_cast<std::int32_t>(a_pref.size()));
    push_lget(c, 4);
    c.push_back(0x6A);
    push_i32(c, '}');
    c.insert(c.end(), {0x3A, 0x00, 0x00});

    push_i32(c, 200);
    push_i32(c, static_cast<std::int32_t>(cap_str.size()));
    push_i32(c, 250);
    push_i32(c, static_cast<std::int32_t>(op_str.size()));
    push_i32(c, 7000);
    push_i32(c, static_cast<std::int32_t>(a_pref.size() + 1));
    push_lget(c, 4);
    c.push_back(0x6A);
    push_i32(c, 8192);
    push_i32(c, 1024);
    push_call(c, 2);
    push_lset(c, 8);

    // Assemble output at 10000 using local 13=cursor
    const auto append_span = [&](std::int32_t src_c, std::uint32_t len_v) {
        push_lget(c, 13);
        push_lset(c, 9);
        push_i32(c, src_c);
        push_lset(c, 10);
        push_i32(c, static_cast<std::int32_t>(len_v));
        push_lset(c, 11);
        emit_memcpy_inline(c, 9, 10, 11, 12);
        push_lget(c, 13);
        push_i32(c, static_cast<std::int32_t>(len_v));
        c.push_back(0x6A);
        push_lset(c, 13);
    };
    const auto append_dyn = [&](std::int32_t src_addr, std::uint32_t len_local) {
        push_lget(c, 13);
        push_lset(c, 9);
        push_i32(c, src_addr);
        push_lset(c, 10);
        push_lget(c, len_local);
        push_lset(c, 11);
        emit_memcpy_inline(c, 9, 10, 11, 12);
        push_lget(c, 13);
        push_lget(c, len_local);
        c.push_back(0x6A);
        push_lset(c, 13);
    };

    push_i32(c, 10000);
    push_lset(c, 13);
    append_span(400, static_cast<std::uint32_t>(w1.size()));
    append_dyn(4096, 6);
    append_span(450, static_cast<std::uint32_t>(w2.size()));
    push_lget(c, 13);
    push_lget(c, 7);
    push_i32(c, -3);
    c.push_back(0x46);
    push_i32(c, '0');
    c.push_back(0x6A);
    c.insert(c.end(), {0x3A, 0x00, 0x00});
    push_lget(c, 13);
    push_i32(c, 1);
    c.push_back(0x6A);
    push_lset(c, 13);
    append_span(500, static_cast<std::uint32_t>(w3.size()));
    append_dyn(8192, 8);
    append_span(550, static_cast<std::uint32_t>(w4.size()));

    push_i32(c, 10000);
    push_lset(c, 9);
    push_lget(c, 13);
    push_i32(c, 10000);
    c.push_back(0x6B);
    push_lset(c, 11);
    emit_pack_return_dyn(c, 9, 11);

    wb.funcs.push_back(std::move(run));
    wb.exports       = {{"memory", 0x02, 0}, {"alloc", 0x00, 3}, {"run", 0x00, 4}};
    wb.data_segments = {
        {200, cap_str},
        {250, op_str},
        {300, a_pref},
        {400, w1},
        {450, w2},
        {500, w3},
        {550, w4},
    };
    return wb.build();
}

std::vector<std::uint8_t> build_loop_invoke_op_wasm(std::int32_t     call_count,
                                                    std::string_view cap_name,
                                                    std::string_view op_name,
                                                    std::string_view args_json) {
    WasmBuilder wb;
    wb.types = {{{WasmBuilder::kI32}, {WasmBuilder::kI32}},
                {{WasmBuilder::kI32, WasmBuilder::kI32}, {WasmBuilder::kI64}},
                {{WasmBuilder::kI32, WasmBuilder::kI32, WasmBuilder::kI32, WasmBuilder::kI32,
                  WasmBuilder::kI32, WasmBuilder::kI32, WasmBuilder::kI32, WasmBuilder::kI32},
                 {WasmBuilder::kI32}}};
    wb.imports = {{"neograph_host", "invoke_op", 0x00, 2}};  // fn 0
    wb.globals = {{WasmBuilder::kI32, true, 16384}};
    wb.funcs.push_back(make_bump_alloc_body(0));  // fn 1

    const std::string ok_out = R"({"writes":{"out":"done"}})";

    WasmBuilder::FuncBody run;
    run.type_idx               = 1;
    run.local_i32_count_groups = {1};  // local 2 = i
    auto& c                    = run.code;
    push_i32(c, 0);
    push_lset(c, 2);
    c.insert(c.end(), {0x02, 0x40, 0x03, 0x40});
    push_lget(c, 2);
    push_i32(c, call_count);
    c.insert(c.end(), {0x4E, 0x0D, 0x01});
    push_i32(c, 256);
    push_i32(c, static_cast<std::int32_t>(cap_name.size()));
    push_i32(c, 512);
    push_i32(c, static_cast<std::int32_t>(op_name.size()));
    push_i32(c, 768);
    push_i32(c, static_cast<std::int32_t>(args_json.size()));
    push_i32(c, 4096);
    push_i32(c, 1024);
    push_call(c, 0);
    c.push_back(0x1A);  // drop
    push_lget(c, 2);
    push_i32(c, 1);
    c.push_back(0x6A);
    push_lset(c, 2);
    c.insert(c.end(), {0x0C, 0x00, 0x0B, 0x0B});
    push_i64(c, static_cast<std::int64_t>((1024ull << 32u) | ok_out.size()));

    wb.funcs.push_back(std::move(run));
    wb.exports = {{"memory", 0x02, 0}, {"alloc", 0x00, 1}, {"run", 0x00, 2}};
    wb.data_segments = {
        {256, std::string(cap_name)},
        {512, std::string(op_name)},
        {768, std::string(args_json)},
        {1024, ok_out},
    };
    return wb.build();
}

std::vector<std::uint8_t> build_oob_artifact_info_wasm() {
    WasmBuilder wb;
    wb.types = {{{WasmBuilder::kI32}, {WasmBuilder::kI32}},
                {{WasmBuilder::kI32, WasmBuilder::kI32}, {WasmBuilder::kI64}},
                {{WasmBuilder::kI64, WasmBuilder::kI32, WasmBuilder::kI32}, {WasmBuilder::kI32}}};
    wb.imports = {{"neograph_host", "artifact_info", 0x00, 2}};
    wb.globals = {{WasmBuilder::kI32, true, 16384}};
    wb.funcs.push_back(make_bump_alloc_body(0));
    WasmBuilder::FuncBody run;
    run.type_idx = 1;
    push_i64(run.code, 1);
    push_i32(run.code, 0x7FFFFFFF);
    push_i32(run.code, 64);
    push_call(run.code, 0);
    run.code.push_back(0x1A);
    push_i64(run.code, 0);
    wb.funcs.push_back(std::move(run));
    wb.exports = {{"memory", 0x02, 0}, {"alloc", 0x00, 1}, {"run", 0x00, 2}};
    return wb.build();
}

std::vector<std::uint8_t> build_alloc_calls_host_wasm() {
    WasmBuilder wb;
    wb.types = {{{WasmBuilder::kI32}, {WasmBuilder::kI32}},
                {{WasmBuilder::kI32, WasmBuilder::kI32}, {WasmBuilder::kI64}},
                {{WasmBuilder::kI64}, {WasmBuilder::kI32}}};
    wb.imports = {{"neograph_host", "artifact_release", 0x00, 2}};
    WasmBuilder::FuncBody bad_alloc;
    bad_alloc.type_idx = 0;
    push_i64(bad_alloc.code, 1);
    push_call(bad_alloc.code, 0);
    bad_alloc.code.push_back(0x1A);
    push_i32(bad_alloc.code, 4096);
    wb.funcs.push_back(std::move(bad_alloc));
    WasmBuilder::FuncBody run;
    run.type_idx = 1;
    push_i64(run.code, 0);
    wb.funcs.push_back(std::move(run));
    wb.exports = {{"memory", 0x02, 0}, {"alloc", 0x00, 1}, {"run", 0x00, 2}};
    return wb.build();
}

std::vector<std::uint8_t> build_read_slice_status_wasm(std::uint32_t slice_cap,
                                                       std::int64_t  offset) {
    WasmBuilder wb;
    wb.types = {
        {{WasmBuilder::kI32}, {WasmBuilder::kI32}},
        {{WasmBuilder::kI32, WasmBuilder::kI32}, {WasmBuilder::kI64}},
        {{WasmBuilder::kI64, WasmBuilder::kI64, WasmBuilder::kI32, WasmBuilder::kI32},
         {WasmBuilder::kI32}},
    };
    wb.imports = {{"neograph_host", "artifact_read_slice", 0x00, 2}};
    wb.globals = {{WasmBuilder::kI32, true, 32768}};
    wb.funcs.push_back(make_bump_alloc_body(0));

    const std::string pref = R"({"writes":{"rc":-)";

    WasmBuilder::FuncBody run;
    run.type_idx               = 1;
    run.local_i32_count_groups = {8};  // 2..9
    run.local_i64_count_groups = {1};  // 10=handle
    auto& c                    = run.code;
    emit_parse_handle_digits(c, 0, 1, 2, 3, 4, 5, 10);
    push_lget(c, 10);
    push_i64(c, offset);
    push_i32(c, 16384);
    push_i32(c, static_cast<std::int32_t>(slice_cap));
    push_call(c, 0);
    push_lset(c, 6);

    // Format rc as -<digit> for rc < 0 else '0'
    push_i32(c, 8192);
    push_lset(c, 7);
    push_i32(c, 1024);
    push_lset(c, 8);
    push_i32(c, static_cast<std::int32_t>(pref.size()));
    push_lset(c, 9);
    emit_memcpy_inline(c, 7, 8, 9, 2);

    push_i32(c, 8192 + static_cast<std::int32_t>(pref.size()));
    push_i32(c, '0');
    push_lget(c, 6);
    c.push_back(0x6B);  // '0' - rc
    c.insert(c.end(), {0x3A, 0x00, 0x00});
    push_i32(c, 8192 + static_cast<std::int32_t>(pref.size()) + 1);
    push_i32(c, '}');
    c.insert(c.end(), {0x3A, 0x00, 0x00});
    push_i32(c, 8192 + static_cast<std::int32_t>(pref.size()) + 2);
    push_i32(c, '}');
    c.insert(c.end(), {0x3A, 0x00, 0x00});

    push_i32(c, 8192);
    push_lset(c, 7);
    push_i32(c, static_cast<std::int32_t>(pref.size() + 3));
    push_lset(c, 9);
    emit_pack_return_dyn(c, 7, 9);

    wb.funcs.push_back(std::move(run));
    wb.exports       = {{"memory", 0x02, 0}, {"alloc", 0x00, 1}, {"run", 0x00, 2}};
    wb.data_segments = {{1024, pref}};
    return wb.build();
}

std::vector<std::uint8_t> build_wasi_import_wasm() {
    WasmBuilder wb;
    wb.types = {{{WasmBuilder::kI32}, {WasmBuilder::kI32}},
                {{WasmBuilder::kI32, WasmBuilder::kI32}, {WasmBuilder::kI64}},
                {{WasmBuilder::kI32, WasmBuilder::kI32, WasmBuilder::kI32, WasmBuilder::kI32},
                 {WasmBuilder::kI32}}};
    wb.imports = {{"wasi_snapshot_preview1", "fd_write", 0x00, 2}};
    wb.globals = {{WasmBuilder::kI32, true, 16384}};
    wb.funcs.push_back(make_bump_alloc_body(0));
    WasmBuilder::FuncBody run;
    run.type_idx = 1;
    push_i64(run.code, 0);
    wb.funcs.push_back(std::move(run));
    wb.exports = {{"memory", 0x02, 0}, {"alloc", 0x00, 1}, {"run", 0x00, 2}};
    return wb.build();
}

std::vector<std::uint8_t> build_pure_static_wasm(std::string_view out_json) {
    WasmBuilder wb;
    wb.types = {{{WasmBuilder::kI32}, {WasmBuilder::kI32}},
                {{WasmBuilder::kI32, WasmBuilder::kI32}, {WasmBuilder::kI64}}};
    wb.globals = {{WasmBuilder::kI32, true, 4096}};
    wb.funcs.push_back(make_bump_alloc_body(0));
    WasmBuilder::FuncBody run;
    run.type_idx = 1;
    push_i64(run.code,
             static_cast<std::int64_t>((1024ull << 32u) | static_cast<std::uint32_t>(out_json.size())));
    wb.funcs.push_back(std::move(run));
    wb.exports       = {{"memory", 0x02, 0}, {"alloc", 0x00, 0}, {"run", 0x00, 1}};
    wb.data_segments = {{1024, std::string(out_json)}};
    return wb.build();
}

struct HostBridgeFixture {
    NativePlugin                           plugin;
    WasmHostCapabilityPack                 vision_pack;
    WasmHostCapabilityPack                 restricted_pack;
    RegistrySnapshot                       registry;
    AdmissionProfile                       profile;
    PolicySnapshot                         policy;
    std::shared_ptr<InMemoryProgramStore>  store;
    std::shared_ptr<EngineGenerationCache> engines;
    std::shared_ptr<ProgramCatalog>        catalog;
    std::shared_ptr<InMemoryCheckpointStore> checkpoints;
    std::shared_ptr<InMemoryProgramTransitionStore> journal;
    std::unique_ptr<ProgramRuntime>        runtime;

    explicit HostBridgeFixture(WasmResourceLimits node_limits = {},
                               WasmHostCallLimits host_limits = {},
                               bool               grant_restricted = false,
                               bool               include_restricted_pack = true)
        : plugin(NativePlugin::load(std::filesystem::path(NEOGRAPH_TEST_NATIVE_PLUGIN_PATH))),
          vision_pack(load_plugin_wasm_host_pack(plugin, "vision.imgproc")),
          restricted_pack(load_plugin_wasm_host_pack(plugin, "vision.restricted")),
          registry(build_registry(plugin, vision_pack, restricted_pack, node_limits, host_limits,
                                  include_restricted_pack)),
          profile(build_profile(registry)),
          policy(build_policy(profile, grant_restricted)),
          store(std::make_shared<InMemoryProgramStore>()),
          engines(std::make_shared<EngineGenerationCache>()),
          catalog(make_catalog(store, registry, engines)),
          checkpoints(std::make_shared<InMemoryCheckpointStore>()),
          journal(std::make_shared<InMemoryProgramTransitionStore>()),
          runtime(make_runtime()) {}

    static std::shared_ptr<ProgramCatalog> make_catalog(
        std::shared_ptr<ProgramStore>          store,
        const RegistrySnapshot&                registry,
        std::shared_ptr<EngineGenerationCache> engines) {
        CatalogConfig cfg{std::move(store), registry, std::move(engines), "wasm-host-test/v1"};
        cfg.host_identity     = "wasm-host-bridge-host";
        cfg.capability_binder = [](const std::vector<ExecutableIdentity>& requested) {
            CatalogCapabilityBinding binding;
            for (const auto& id : requested) {
                binding.receipts.push_back({id, id.implementation_digest});
            }
            return binding;
        };
        return std::make_shared<ProgramCatalog>(std::move(cfg));
    }

    static RegistrySnapshot build_registry(const NativePlugin&          plugin,
                                           const WasmHostCapabilityPack& vision_pack,
                                           const WasmHostCapabilityPack& restricted_pack,
                                           WasmResourceLimits           node_limits,
                                           WasmHostCallLimits           host_limits,
                                           bool                         include_restricted_pack) {
        RegistrySnapshotBuilder b;
        b.add_wasm_host_pack(
            make_plugin_wasm_host_pack_manifest(plugin, "vision.imgproc", "1.0.0",
                                                "wasm-host-bridge-host", {}, {"vision.compute"},
                                                ExecutionGuarantee::Recorded),
            vision_pack);
        if (include_restricted_pack) {
            b.add_wasm_host_pack(
                make_plugin_wasm_host_pack_manifest(plugin, "vision.restricted", "1.0.0",
                                                    "wasm-host-bridge-host", {}, {"vision.secret"},
                                                    ExecutionGuarantee::Recorded),
                restricted_pack);
        }
        b.add_core_wasm_node(manifest(ExecutableKind::Node, std::string(CORE_WASM_NODE_NAME), '1'),
                             node_limits, host_limits);
        b.add_core_wasm_condition(
            manifest(ExecutableKind::Condition, std::string(CORE_WASM_CONDITION_NAME), 'c'),
            node_limits, host_limits);
        b.add_reducer(manifest(ExecutableKind::Reducer, "overwrite", '2'),
                      [](const json&, const json& incoming) { return incoming; });
        return std::move(b).build();
    }

    static AdmissionProfile build_profile(const RegistrySnapshot& registry) {
        AdmissionProfileBuilder b;
        b.id("wasm-host-profile")
            .semantic_version("1.0.0")
            .registry(registry)
            .mode(AdmissionMode::TrustedEmbedding)
            .max_program_schema_version(PROGRAM_SCHEMA_VERSION_V4)
            .minimum_execution_guarantee(ExecutionGuarantee::Recorded)
            .allow_source_kind(SourceKind::CppBuilder)
            .allow_effect_mode(EffectMode::Brokered)
            .allow_effect_mode(EffectMode::TrustedNative);
        for (const auto& id : registry.identities()) b.allow_executable(id);
        return std::move(b).build();
    }

    static PolicySnapshot build_policy(const AdmissionProfile& profile, bool grant_restricted) {
        PolicySnapshotBuilder b;
        b.id("wasm-host-policy")
            .semantic_version("1.0.0")
            .owner_scope("tenant:runtime")
            .admission_profile(profile)
            .minimum_execution_guarantee(ExecutionGuarantee::Recorded)
            .budget_ceiling(BudgetLimits{10000, 1000, 1000, 2, 4, 20, 1, 0, 0})
            .allow_capability(std::string(TRUSTED_NATIVE_CAPABILITY))
            .allow_capability("vision.imgproc")
            .allow_effect("vision.compute");
        if (grant_restricted) {
            b.allow_capability("vision.restricted");
            b.allow_effect("vision.secret");
        }
        return std::move(b).build();
    }

    std::unique_ptr<ProgramRuntime> make_runtime() const {
        RuntimeConfig cfg{catalog, checkpoints, {}, journal, 2, {}};
        return std::make_unique<ProgramRuntime>(std::move(cfg));
    }

    ProgramVersion admit_def(json definition, const ProgramCompilerConfig& cfg = {"wasm-host-test/v1"}) {
        json doc{{"program_schema_version", 1},
                 {"input_contract", json{{"schema_version", 1}, {"schema", json::object()}}},
                 {"output_contract", json{{"schema_version", 1}, {"schema", json::object()}}},
                 {"root",
                  json{{"op", "call_core"}, {"name", "main"}, {"definition", std::move(definition)}}},
                 {"declared_budget_requirements", budget_requirements()}};
        const ProgramCompiler compiler(registry, cfg);
        const auto            bundle = compiler.compile(
            ProgramSource::from_cpp_builder("test:host-bridge", PROGRAM_SCHEMA_VERSION_V1, doc));
        return catalog->admit(bundle, ProgramAdmission{"tenant:runtime", profile, policy, {}});
    }
};

RunBudget host_budget() {
    return RunBudget{10000, 1000, 1000, 1, 1, 20, 0, 0, 0};
}

json chan_val(const ProgramResult& outcome, std::string_view ch) {
    return outcome.output().at("channels").at(std::string(ch)).at("value");
}

std::string fail_msg(const ProgramResult& outcome) {
    if (!outcome.failure()) return {};
    return outcome.failure()->code + ": " + outcome.failure()->message + " " +
           outcome.failure()->witness.dump();
}

TEST(ProgramWasmHostBridgeTest, EndToEndZeroCopyImagePipelineAndRunEndReclaim) {
    HostBridgeFixture fx;
    const auto stats_before =
        fx.vision_pack
            .invoke("stats", json::object(), *std::make_shared<WasmArtifactArena>(), nullptr, 1024)
            .result_json;

    const auto prod_wasm = build_invoke_op_writer_wasm(
        "vision.imgproc", "create_image", R"({"width":16,"height":16,"seed":10})", "art");
    const auto cons_wasm = build_zero_copy_consumer_wasm();

    json def{
        {"schema_version", 1},
        {"name", "main"},
        {"channels",
         json{{"art", json{{"reducer", "overwrite"}, {"initial", json::object()}}},
              {"info", json{{"reducer", "overwrite"}, {"initial", json::object()}}},
              {"slice_match", json{{"reducer", "overwrite"}, {"initial", 0}}},
              {"threshold", json{{"reducer", "overwrite"}, {"initial", json::object()}}},
              {"released", json{{"reducer", "overwrite"}, {"initial", 0}}}}},
        {"nodes",
         json{{"producer",
               json{{"type", std::string(CORE_WASM_NODE_NAME)},
                    {"wasm_base64", encode_wasm(prod_wasm)},
                    {"writes", json::array({"art"})},
                    {"host_capabilities", json::array({"vision.imgproc"})}}},
              {"consumer",
               json{{"type", std::string(CORE_WASM_NODE_NAME)},
                    {"wasm_base64", encode_wasm(cons_wasm)},
                    {"reads", json::array({"art"})},
                    {"writes",
                     json::array({"info", "slice_match", "threshold", "released"})},
                    {"allow_artifact_handles", true},
                    {"host_capabilities", json::array({"vision.imgproc"})}}}}},
        {"edges", json::array({json{{"from", "__start__"}, {"to", "producer"}},
                               json{{"from", "producer"}, {"to", "consumer"}},
                               json{{"from", "consumer"}, {"to", "__end__"}}})},
        {"conditional_edges", json::array()}};

    const auto version = fx.admit_def(def);
    ProgramInvocation inv{json::object(), host_budget(), "trace-zerocopy", {}};
    inv.requested_run_id = "zc-1";
    const auto outcome   = fx.runtime->start("tenant:runtime", version, std::move(inv)).wait();
    ASSERT_EQ(outcome.status(), ProgramTerminalStatus::Completed) << fail_msg(outcome);

    EXPECT_EQ(chan_val(outcome, "slice_match"), 1);
    EXPECT_EQ(chan_val(outcome, "released"), 1);
    EXPECT_EQ(chan_val(outcome, "info").at("kind"), "image");
    EXPECT_EQ(chan_val(outcome, "info").at("byte_length"), 256);
    EXPECT_EQ(chan_val(outcome, "threshold").at("same_ptr"), true);
    EXPECT_EQ(chan_val(outcome, "threshold").at("ptr"), chan_val(outcome, "art").at("ptr"));
    // bytes [0..255] have values 10..265 mod 256 -> values [200..255] = 56 bytes >= 200
    EXPECT_EQ(chan_val(outcome, "threshold").at("count"), 56);

    const auto stats_after =
        fx.vision_pack
            .invoke("stats", json::object(), *std::make_shared<WasmArtifactArena>(), nullptr, 1024)
            .result_json;
    EXPECT_EQ(stats_after.at("alloc_count").get<std::uint64_t>(),
              stats_before.at("alloc_count").get<std::uint64_t>() + 1u);
    EXPECT_EQ(stats_after.at("release_count").get<std::uint64_t>(),
              stats_before.at("release_count").get<std::uint64_t>() + 1u);
}

TEST(ProgramWasmHostBridgeTest, ConditionArtifactInspectionAndDeviceOnlyTensorAutoReclaim) {
    HostBridgeFixture fx;
    const auto stats_before =
        fx.vision_pack
            .invoke("stats", json::object(), *std::make_shared<WasmArtifactArena>(), nullptr, 1024)
            .result_json;

    // Step 1: producer creates wide image + device tensor. Condition inspects image width (32 -> "wide")
    // Step 2 ("wide" branch): device consumer reads device_only tensor info, fails read_slice (-3), sums tensor.
    const auto prod_img = build_invoke_op_writer_wasm(
        "vision.imgproc", "create_image", R"({"width":32,"height":8,"seed":1})", "img");
    const auto prod_dev = build_invoke_op_writer_wasm(
        "vision.imgproc", "create_device_tensor", R"({"base":2})", "dev");
    const auto cond_wasm = build_condition_width_router_wasm();
    const auto dev_cons  = build_device_tensor_consumer_wasm();
    const auto narrow_fallback = build_pure_static_wasm(R"({"writes":{"route":"narrow"}})");

    json def{
        {"schema_version", 1},
        {"name", "main"},
        {"channels",
         json{{"img", json{{"reducer", "overwrite"}, {"initial", json::object()}}},
              {"dev", json{{"reducer", "overwrite"}, {"initial", json::object()}}},
              {"info", json{{"reducer", "overwrite"}, {"initial", json::object()}}},
              {"read_denied", json{{"reducer", "overwrite"}, {"initial", 0}}},
              {"sum", json{{"reducer", "overwrite"}, {"initial", json::object()}}},
              {"route", json{{"reducer", "overwrite"}, {"initial", ""}}}}},
        {"nodes",
         json{{"make_img",
               json{{"type", std::string(CORE_WASM_NODE_NAME)},
                    {"wasm_base64", encode_wasm(prod_img)},
                    {"writes", json::array({"img"})},
                    {"host_capabilities", json::array({"vision.imgproc"})}}},
              {"make_dev",
               json{{"type", std::string(CORE_WASM_NODE_NAME)},
                    {"wasm_base64", encode_wasm(prod_dev)},
                    {"writes", json::array({"dev"})},
                    {"host_capabilities", json::array({"vision.imgproc"})}}},
              {"consume_dev",
               json{{"type", std::string(CORE_WASM_NODE_NAME)},
                    {"wasm_base64", encode_wasm(dev_cons)},
                    {"reads", json::array({"dev"})},
                    {"writes", json::array({"info", "read_denied", "sum"})},
                    {"allow_artifact_handles", true},
                    {"host_capabilities", json::array({"vision.imgproc"})}}},
              {"narrow_end",
               json{{"type", std::string(CORE_WASM_NODE_NAME)},
                    {"wasm_base64", encode_wasm(narrow_fallback)}}}}},
        {"edges", json::array({json{{"from", "__start__"}, {"to", "make_img"}},
                               json{{"from", "make_img"}, {"to", "make_dev"}},
                               json{{"from", "consume_dev"}, {"to", "__end__"}},
                               json{{"from", "narrow_end"}, {"to", "__end__"}}})},
        {"conditional_edges",
         json::array({json{{"from", "make_dev"},
                           {"condition", std::string(CORE_WASM_CONDITION_NAME)},
                           {"config",
                            json{{"wasm_base64", encode_wasm(cond_wasm)},
                                 {"reads", json::array({"img"})},
                                 {"allow_artifact_handles", true}}},
                           {"routes",
                            json{{"wide", "consume_dev"}, {"narrow", "narrow_end"}}}}})}};

    const auto version = fx.admit_def(def);
    ProgramInvocation inv{json::object(), host_budget(), "trace-cond-dev", {}};
    inv.requested_run_id = "dev-cond-1";
    const auto outcome   = fx.runtime->start("tenant:runtime", version, std::move(inv)).wait();
    ASSERT_EQ(outcome.status(), ProgramTerminalStatus::Completed) << fail_msg(outcome);

    EXPECT_EQ(chan_val(outcome, "read_denied"), 1);
    EXPECT_EQ(chan_val(outcome, "info").at("device_only"), true);
    EXPECT_EQ(chan_val(outcome, "info").at("host_readable"), false);
    // base=2 -> [2, 3, 4, 5] -> sum = 14.0
    EXPECT_DOUBLE_EQ(chan_val(outcome, "sum").at("sum").get<double>(), 14.0);

    // Explicitly neither img nor dev was manually released; run end arena destruction reclaims both.
    const auto stats_after =
        fx.vision_pack
            .invoke("stats", json::object(), *std::make_shared<WasmArtifactArena>(), nullptr, 1024)
            .result_json;
    EXPECT_EQ(stats_after.at("alloc_count").get<std::uint64_t>(),
              stats_before.at("alloc_count").get<std::uint64_t>() + 1u);
    EXPECT_EQ(stats_after.at("release_count").get<std::uint64_t>(),
              stats_before.at("release_count").get<std::uint64_t>() + 1u);
    EXPECT_EQ(stats_after.at("device_alloc_count").get<std::uint64_t>(),
              stats_before.at("device_alloc_count").get<std::uint64_t>() + 1u);
    EXPECT_EQ(stats_after.at("device_release_count").get<std::uint64_t>(),
              stats_before.at("device_release_count").get<std::uint64_t>() + 1u);
}

TEST(ProgramWasmHostBridgeTest, SecurityAndCapabilityAdmissionEnforcements) {
    // 1. Node declaring only ["vision.imgproc"] calling "vision.restricted" traps HostCapabilityDenied.
    {
        HostBridgeFixture fx;
        const auto wasm =
            build_invoke_op_writer_wasm("vision.restricted", "secret", "{}", "out");
        json def{{"schema_version", 1},
                 {"name", "main"},
                 {"channels", json{{"out", json{{"reducer", "overwrite"}, {"initial", ""}}}}},
                 {"nodes",
                  json{{"evil", json{{"type", std::string(CORE_WASM_NODE_NAME)},
                                     {"wasm_base64", encode_wasm(wasm)},
                                     {"host_capabilities", json::array({"vision.imgproc"})}}}}},
                 {"edges", json::array({json{{"from", "__start__"}, {"to", "evil"}},
                                        json{{"from", "evil"}, {"to", "__end__"}}})},
                 {"conditional_edges", json::array()}};
        const auto ver = fx.admit_def(def);
        ProgramInvocation inv{json::object(), host_budget(), "t-cap", {}};
        inv.requested_run_id = "cap-deny-1";
        const auto outcome   = fx.runtime->start("tenant:runtime", ver, std::move(inv)).wait();
        EXPECT_EQ(outcome.status(), ProgramTerminalStatus::Failed);
        EXPECT_NE(fail_msg(outcome).find("host_capability_denied"), std::string::npos)
            << fail_msg(outcome);
    }

    // 2. Program declaring "vision.restricted" fails Policy admission unless policy grants it.
    {
        HostBridgeFixture fx({}, {}, /*grant_restricted=*/false);
        const auto wasm =
            build_invoke_op_writer_wasm("vision.restricted", "secret", "{}", "out");
        json def{
            {"schema_version", 1},
            {"name", "main"},
            {"channels", json{{"out", json{{"reducer", "overwrite"}, {"initial", ""}}}}},
            {"nodes",
             json{{"work", json{{"type", std::string(CORE_WASM_NODE_NAME)},
                                {"wasm_base64", encode_wasm(wasm)},
                                {"host_capabilities", json::array({"vision.restricted"})}}}}},
            {"edges", json::array({json{{"from", "__start__"}, {"to", "work"}},
                                   json{{"from", "work"}, {"to", "__end__"}}})},
            {"conditional_edges", json::array()}};
        EXPECT_THROW((void)fx.admit_def(def), ProgramAdmissionError);
    }

    // 3. Undeclared capability at compile time fails with P_WASM_HOST_CAPABILITY_MISSING.
    {
        HostBridgeFixture fx({}, {}, false, /*include_restricted_pack=*/false);
        const auto wasm =
            build_invoke_op_writer_wasm("vision.restricted", "secret", "{}", "out");
        json def{
            {"schema_version", 1},
            {"name", "main"},
            {"channels", json{{"out", json{{"reducer", "overwrite"}, {"initial", ""}}}}},
            {"nodes",
             json{{"work", json{{"type", std::string(CORE_WASM_NODE_NAME)},
                                {"wasm_base64", encode_wasm(wasm)},
                                {"host_capabilities", json::array({"vision.restricted"})}}}}},
            {"edges", json::array({json{{"from", "__start__"}, {"to", "work"}},
                                   json{{"from", "work"}, {"to", "__end__"}}})},
            {"conditional_edges", json::array()}};
        EXPECT_THROW((void)fx.admit_def(def), ProgramCompileError);
    }

    // 4. Undeclared imports (WASI, invoke_op without host_capabilities, artifact_info without flag) fail P_WASM_UNSUPPORTED_IMPORT.
    {
        HostBridgeFixture fx;
        const auto wasi_wasm = build_wasi_import_wasm();
        const auto inv_wasm  = build_invoke_op_writer_wasm("vision.imgproc", "stats", "{}", "out");
        const auto info_wasm = build_oob_artifact_info_wasm();
        for (const auto& [cfg_extra, wasm_bytes] : std::vector<std::pair<json, std::vector<std::uint8_t>>>{
                 {json{{"allow_artifact_handles", true}}, wasi_wasm},
                 {json{{"allow_artifact_handles", true}}, inv_wasm},
                 {json{{"host_capabilities", json::array({"vision.imgproc"})}}, info_wasm}}) {
            json node_cfg = cfg_extra;
            node_cfg["type"]        = std::string(CORE_WASM_NODE_NAME);
            node_cfg["wasm_base64"] = encode_wasm(wasm_bytes);
            json def{{"schema_version", 1},
                     {"name", "main"},
                     {"channels", json{{"out", json{{"reducer", "overwrite"}, {"initial", ""}}}}},
                     {"nodes", json{{"work", std::move(node_cfg)}}},
                     {"edges", json::array({json{{"from", "__start__"}, {"to", "work"}},
                                            json{{"from", "work"}, {"to", "__end__"}}})},
                     {"conditional_edges", json::array()}};
            try {
                (void)fx.admit_def(def);
                FAIL() << "Expected P_WASM_UNSUPPORTED_IMPORT";
            } catch (const ProgramCompileError& err) {
                bool found = false;
                for (const auto& d : err.diagnostics()) {
                    if (d.code == "P_WASM_UNSUPPORTED_IMPORT") found = true;
                }
                EXPECT_TRUE(found);
            }
        }
    }

    // 5. Condition requirement closure propagates "vision.restricted" to admission policy!
    {
        HostBridgeFixture fx({}, {}, /*grant_restricted=*/false);
        // Reuse any valid condition referencing "vision.restricted" via invoke_op or host_capabilities.
        const auto ok_cond = [] {
            WasmBuilder wb;
            wb.types = {{{WasmBuilder::kI32}, {WasmBuilder::kI32}},
                        {{WasmBuilder::kI32, WasmBuilder::kI32}, {WasmBuilder::kI64}}};
            wb.globals = {{WasmBuilder::kI32, true, 4096}};
            wb.funcs.push_back(make_bump_alloc_body(0));
            WasmBuilder::FuncBody cond;
            cond.type_idx = 1;
            push_i64(cond.code, static_cast<std::int64_t>((1024ull << 32u) | 2u));
            wb.funcs.push_back(std::move(cond));
            wb.exports       = {{"memory", 0x02, 0}, {"alloc", 0x00, 0}, {"condition", 0x00, 1}};
            wb.data_segments = {{1024, "go"}};
            return wb.build();
        }();
        const auto ok_node = build_pure_static_wasm(R"({"writes":{"out":"ok"}})");
        json       def{
            {"schema_version", 1},
            {"name", "main"},
            {"channels", json{{"out", json{{"reducer", "overwrite"}, {"initial", ""}}}}},
            {"nodes", json{{"entry", json{{"type", std::string(CORE_WASM_NODE_NAME)},
                                          {"wasm_base64", encode_wasm(ok_node)}}}}},
            {"edges", json::array({json{{"from", "__start__"}, {"to", "entry"}}})},
            {"conditional_edges",
             json::array({json{
                 {"from", "entry"},
                 {"condition", std::string(CORE_WASM_CONDITION_NAME)},
                 {"config", json{{"wasm_base64", encode_wasm(ok_cond)},
                                 {"host_capabilities", json::array({"vision.restricted"})}}},
                 {"routes", json{{"go", "__end__"}}}}})}};
        EXPECT_THROW((void)fx.admit_def(def), ProgramAdmissionError);
    }
}

TEST(ProgramWasmHostBridgeTest, LimitsFuelOobAllocIsolationAndSizeCaps) {
    // 1. max_host_calls_per_invocation trap
    {
        WasmHostCallLimits hl;
        hl.max_host_calls_per_invocation = 2;
        HostBridgeFixture fx({}, hl);
        const auto wasm = build_loop_invoke_op_wasm(4, "vision.imgproc", "stats", "{}");
        json def{
            {"schema_version", 1},
            {"name", "main"},
            {"channels", json{{"out", json{{"reducer", "overwrite"}, {"initial", ""}}}}},
            {"nodes",
             json{{"work", json{{"type", std::string(CORE_WASM_NODE_NAME)},
                                {"wasm_base64", encode_wasm(wasm)},
                                {"host_capabilities", json::array({"vision.imgproc"})}}}}},
            {"edges", json::array({json{{"from", "__start__"}, {"to", "work"}},
                                   json{{"from", "work"}, {"to", "__end__"}}})},
            {"conditional_edges", json::array()}};
        const auto ver = fx.admit_def(def);
        ProgramInvocation inv{json::object(), host_budget(), "t-calls", {}};
        inv.requested_run_id = "calls-1";
        const auto outcome   = fx.runtime->start("tenant:runtime", ver, std::move(inv)).wait();
        EXPECT_EQ(outcome.status(), ProgramTerminalStatus::Failed);
        EXPECT_NE(fail_msg(outcome).find("host_call_limit_exceeded"), std::string::npos)
            << fail_msg(outcome);
    }

    // 2. fuel_cost_per_host_call exhaustion + cannot request lower fuel_cost_per_host_call
    {
        WasmHostCallLimits hl;
        hl.fuel_cost_per_host_call = 50000;
        HostBridgeFixture fx({}, hl);
        const auto wasm = build_loop_invoke_op_wasm(3, "vision.imgproc", "stats", "{}");
        json lower_cfg{{"schema_version", 1},
                       {"name", "main"},
                       {"channels", json{{"out", json{{"reducer", "overwrite"}, {"initial", ""}}}}},
                       {"nodes",
                        json{{"work", json{{"type", std::string(CORE_WASM_NODE_NAME)},
                                           {"wasm_base64", encode_wasm(wasm)},
                                           {"host_capabilities", json::array({"vision.imgproc"})},
                                           {"host_call_limits",
                                            json{{"fuel_cost_per_host_call", 100}}}}}}},
                       {"edges", json::array({json{{"from", "__start__"}, {"to", "work"}},
                                              json{{"from", "work"}, {"to", "__end__"}}})},
                       {"conditional_edges", json::array()}};
        EXPECT_THROW((void)fx.admit_def(lower_cfg), ProgramCompileError);

        json tight_fuel{
            {"schema_version", 1},
            {"name", "main"},
            {"channels", json{{"out", json{{"reducer", "overwrite"}, {"initial", ""}}}}},
            {"nodes",
             json{{"work", json{{"type", std::string(CORE_WASM_NODE_NAME)},
                                {"wasm_base64", encode_wasm(wasm)},
                                {"host_capabilities", json::array({"vision.imgproc"})},
                                {"resource_limits", json{{"max_instruction_fuel", 120000}}}}}}},
            {"edges", json::array({json{{"from", "__start__"}, {"to", "work"}},
                                   json{{"from", "work"}, {"to", "__end__"}}})},
            {"conditional_edges", json::array()}};
        const auto ver = fx.admit_def(tight_fuel);
        ProgramInvocation inv{json::object(), host_budget(), "t-hfuel", {}};
        inv.requested_run_id = "hfuel-1";
        const auto outcome   = fx.runtime->start("tenant:runtime", ver, std::move(inv)).wait();
        EXPECT_EQ(outcome.status(), ProgramTerminalStatus::Failed);
        EXPECT_NE(fail_msg(outcome).find("fuel_exhausted"), std::string::npos)
            << fail_msg(outcome);
    }

    // 3. max_host_arg_bytes, max_host_result_bytes, max_slice_read_bytes return -5 cleanly
    {
        WasmHostCallLimits hl;
        hl.max_host_arg_bytes    = 8;
        hl.max_host_result_bytes = 256;
        hl.max_slice_read_bytes  = 4;
        HostBridgeFixture fx({}, hl);
        const auto big_arg_wasm = build_invoke_op_writer_wasm(
            "vision.imgproc", "create_image", R"({"width":16,"height":16})", "res1");
        const auto big_res_wasm = build_invoke_op_writer_wasm(
            "vision.imgproc", "oversize_result", "{}", "res2", 4096);
        const auto prod_img = build_invoke_op_writer_wasm(
            "vision.imgproc", "create_image", R"({"width":8,"height":8})", "img");
        const auto slice_too_big = build_read_slice_status_wasm(32, 0);

        // big arg -> -5; big result -> -5; big slice read -> -5
        WasmHostCallLimits ok_arg_hl;
        ok_arg_hl.max_host_arg_bytes    = 64;
        ok_arg_hl.max_host_result_bytes = 256;
        ok_arg_hl.max_slice_read_bytes  = 4;
        HostBridgeFixture fx2({}, ok_arg_hl);

        json def1{
            {"schema_version", 1},
            {"name", "main"},
            {"channels", json{{"res1", json{{"reducer", "overwrite"}, {"initial", json::object()}}}}},
            {"nodes",
             json{{"n1", json{{"type", std::string(CORE_WASM_NODE_NAME)},
                              {"wasm_base64", encode_wasm(big_arg_wasm)},
                              {"host_capabilities", json::array({"vision.imgproc"})}}}}},
            {"edges", json::array({json{{"from", "__start__"}, {"to", "n1"}},
                                   json{{"from", "n1"}, {"to", "__end__"}}})},
            {"conditional_edges", json::array()}};
        const auto v1 = fx.admit_def(def1);
        ProgramInvocation i1{json::object(), host_budget(), "t-arg", {}};
        i1.requested_run_id = "arg-1";
        const auto r1       = fx.runtime->start("tenant:runtime", v1, std::move(i1)).wait();
        ASSERT_EQ(r1.status(), ProgramTerminalStatus::Completed) << fail_msg(r1);
        EXPECT_EQ(chan_val(r1, "res1").at("rc"), -5);

        json def2{
            {"schema_version", 1},
            {"name", "main"},
            {"channels",
             json{{"res2", json{{"reducer", "overwrite"}, {"initial", json::object()}}},
                  {"img", json{{"reducer", "overwrite"}, {"initial", json::object()}}},
                  {"rc", json{{"reducer", "overwrite"}, {"initial", 0}}}}},
            {"nodes",
             json{{"n1", json{{"type", std::string(CORE_WASM_NODE_NAME)},
                              {"wasm_base64", encode_wasm(big_res_wasm)},
                              {"writes", json::array({"res2"})},
                              {"host_capabilities", json::array({"vision.imgproc"})}}},
                  {"n2", json{{"type", std::string(CORE_WASM_NODE_NAME)},
                              {"wasm_base64", encode_wasm(prod_img)},
                              {"writes", json::array({"img"})},
                              {"host_capabilities", json::array({"vision.imgproc"})}}},
                  {"n3", json{{"type", std::string(CORE_WASM_NODE_NAME)},
                              {"wasm_base64", encode_wasm(slice_too_big)},
                              {"reads", json::array({"img"})},
                              {"writes", json::array({"rc"})},
                              {"allow_artifact_handles", true}}}}},
            {"edges", json::array({json{{"from", "__start__"}, {"to", "n1"}},
                                   json{{"from", "n1"}, {"to", "n2"}},
                                   json{{"from", "n2"}, {"to", "n3"}},
                                   json{{"from", "n3"}, {"to", "__end__"}}})},
            {"conditional_edges", json::array()}};
        const auto v2 = fx2.admit_def(def2);
        ProgramInvocation i2{json::object(), host_budget(), "t-res-slice", {}};
        i2.requested_run_id = "res-slice-1";
        const auto r2       = fx2.runtime->start("tenant:runtime", v2, std::move(i2)).wait();
        ASSERT_EQ(r2.status(), ProgramTerminalStatus::Completed) << fail_msg(r2);
        EXPECT_EQ(chan_val(r2, "res2").at("rc"), -5);
        EXPECT_EQ(chan_val(r2, "rc"), -5);
    }

    // 4. Guest OOB pointer -> MemoryOutOfBounds trap; host import inside alloc() -> HostCapabilityDenied trap.
    {
        HostBridgeFixture fx;
        const auto        oob_wasm   = build_oob_artifact_info_wasm();
        const auto        alloc_wasm = build_alloc_calls_host_wasm();

        for (const auto& [name, wasm_bytes, expected_trap] :
             std::vector<std::tuple<std::string, std::vector<std::uint8_t>, std::string>>{
                 {"oob-1", oob_wasm, "memory_out_of_bounds"},
                 {"alloc-host-1", alloc_wasm, "host_capability_denied"}}) {
            json def{{"schema_version", 1},
                     {"name", "main"},
                     {"channels", json{{"out", json{{"reducer", "overwrite"}, {"initial", ""}}}}},
                     {"nodes",
                      json{{"bad", json{{"type", std::string(CORE_WASM_NODE_NAME)},
                                        {"wasm_base64", encode_wasm(wasm_bytes)},
                                        {"allow_artifact_handles", true}}}}},
                     {"edges", json::array({json{{"from", "__start__"}, {"to", "bad"}},
                                            json{{"from", "bad"}, {"to", "__end__"}}})},
                     {"conditional_edges", json::array()}};
            const auto ver = fx.admit_def(def);
            ProgramInvocation inv{json::object(), host_budget(), "t-" + name, {}};
            inv.requested_run_id = name;
            const auto outcome   = fx.runtime->start("tenant:runtime", ver, std::move(inv)).wait();
            EXPECT_EQ(outcome.status(), ProgramTerminalStatus::Failed);
            EXPECT_NE(fail_msg(outcome).find(expected_trap), std::string::npos)
                << fail_msg(outcome);
        }
    }
}

TEST(ProgramWasmHostBridgeTest, ArenaAbaLimitsFingerprintAndBundleIdInvariance) {
    // 1. ABA, cross-arena isolation, max_artifacts, max_total_bytes
    {
        WasmArtifactArena a1(WasmArtifactArenaLimits{2u, 10u});
        WasmArtifactArena a2;

        const auto h1 = a1.put_bytes({1, 2, 3, 4});
        EXPECT_TRUE(bool(h1));
        EXPECT_LT(h1.id, (1ull << 52));
        EXPECT_FALSE(a2.describe(h1).has_value());
        EXPECT_FALSE(a2.release(h1));

        const auto h2 = a1.put_bytes({5, 6, 7, 8});
        EXPECT_THROW((void)a1.put_bytes({9}), std::length_error);  // max_artifacts=2

        EXPECT_TRUE(a1.release(h1));
        EXPECT_FALSE(a1.describe(h1).has_value());
        EXPECT_THROW((void)a1.put_bytes({1, 2, 3, 4, 5, 6, 7}), std::length_error);  // 4+7>10!

        const auto h3 = a1.put_bytes({1, 2});
        EXPECT_NE(h3.id, h1.id);  // Never reuses released handle ID (ABA safe)
    }

    // 2. Registering host packs preserves pure bundle IDs and strict execution.
    {
        HostBridgeFixture fx;
        const auto pure_wasm = build_pure_static_wasm(R"({"writes":{"out":"pure"}})");
        json def{{"schema_version", 1},
                 {"name", "main"},
                 {"channels", json{{"out", json{{"reducer", "overwrite"}, {"initial", ""}}}}},
                 {"nodes", json{{"work", json{{"type", std::string(CORE_WASM_NODE_NAME)},
                                              {"wasm_base64", encode_wasm(pure_wasm)}}}}},
                 {"edges", json::array({json{{"from", "__start__"}, {"to", "work"}},
                                        json{{"from", "work"}, {"to", "__end__"}}})},
                 {"conditional_edges", json::array()}};

        RegistrySnapshotBuilder pure_reg_b;
        pure_reg_b.add_core_wasm_node(
            manifest(ExecutableKind::Node, std::string(CORE_WASM_NODE_NAME), '1'));
        pure_reg_b.add_reducer(manifest(ExecutableKind::Reducer, "overwrite", '2'),
                               [](const json&, const json& incoming) { return incoming; });
        const auto pure_reg = std::move(pure_reg_b).build();

        json doc{{"program_schema_version", 1},
                 {"input_contract", json{{"schema_version", 1}, {"schema", json::object()}}},
                 {"output_contract", json{{"schema_version", 1}, {"schema", json::object()}}},
                 {"root", json{{"op", "call_core"}, {"name", "main"}, {"definition", def}}},
                 {"declared_budget_requirements", budget_requirements()}};
        const auto src = ProgramSource::from_cpp_builder("test:pure", PROGRAM_SCHEMA_VERSION_V1, doc);

        try {
            const auto pure_bundle =
                ProgramCompiler(pure_reg, ProgramCompilerConfig{"cmp/v1"}).compile(src);
            const auto bundle_with_packs =
                ProgramCompiler(fx.registry, ProgramCompilerConfig{"cmp/v1"}).compile(src);

            EXPECT_EQ(pure_bundle.execution_guarantee(), ExecutionGuarantee::Strict);
            EXPECT_EQ(bundle_with_packs.execution_guarantee(), ExecutionGuarantee::Strict);
            // Pure nodes omit host capability fields from canonical artifacts.
            const auto j1 =
                json::parse(pure_bundle.serialize_canonical()).at("sealed_wasm_artifacts").at(0);
            const auto j2 =
                json::parse(bundle_with_packs.serialize_canonical()).at("sealed_wasm_artifacts").at(0);
            EXPECT_EQ(j1, j2);
            EXPECT_FALSE(j2.contains("host_capabilities"));
            EXPECT_FALSE(j2.contains("allow_artifact_handles"));
            EXPECT_FALSE(j2.contains("host_call_limits"));

            // Registry fingerprint changes when pack manifest/limits change:
            EXPECT_NE(fx.registry.fingerprint(), pure_reg.fingerprint());
        } catch (const ProgramCompileError& err) {
            std::string msg;
            for (const auto& d : err.diagnostics()) {
                msg += d.code + ":" + d.message + " ";
            }
            FAIL() << "Pure bundle compile failed: " << msg;
        }
    }

    // 3. Multi-threaded concurrent runs share one compiled ProgramVersion safely without cross-talk.
    {
        HostBridgeFixture fx;
        const auto prod_wasm = build_invoke_op_writer_wasm(
            "vision.imgproc", "create_image", R"({"width":8,"height":8,"seed":10})", "art");
        const auto cons_wasm = build_zero_copy_consumer_wasm();
        json       def{
            {"schema_version", 1},
            {"name", "main"},
            {"channels",
             json{{"art", json{{"reducer", "overwrite"}, {"initial", json::object()}}},
                  {"info", json{{"reducer", "overwrite"}, {"initial", json::object()}}},
                  {"slice_match", json{{"reducer", "overwrite"}, {"initial", 0}}},
                  {"threshold", json{{"reducer", "overwrite"}, {"initial", json::object()}}},
                  {"released", json{{"reducer", "overwrite"}, {"initial", 0}}}}},
            {"nodes",
             json{{"p", json{{"type", std::string(CORE_WASM_NODE_NAME)},
                             {"wasm_base64", encode_wasm(prod_wasm)},
                             {"writes", json::array({"art"})},
                             {"host_capabilities", json::array({"vision.imgproc"})}}},
                  {"c", json{{"type", std::string(CORE_WASM_NODE_NAME)},
                             {"wasm_base64", encode_wasm(cons_wasm)},
                             {"reads", json::array({"art"})},
                             {"writes",
                              json::array({"info", "slice_match", "threshold", "released"})},
                             {"allow_artifact_handles", true},
                             {"host_capabilities", json::array({"vision.imgproc"})}}}}},
            {"edges", json::array({json{{"from", "__start__"}, {"to", "p"}},
                                   json{{"from", "p"}, {"to", "c"}},
                                   json{{"from", "c"}, {"to", "__end__"}}})},
            {"conditional_edges", json::array()}};

        const auto version = fx.admit_def(def);
        std::vector<std::future<ProgramResult>> futures;
        for (int i = 0; i < 6; ++i) {
            futures.push_back(std::async(std::launch::async, [&fx, &version, i]() {
                ProgramInvocation inv{json::object(), host_budget(), "t-mt-" + std::to_string(i),
                                      {}};
                inv.requested_run_id = "mt-" + std::to_string(i);
                return fx.runtime->start("tenant:runtime", version, std::move(inv)).wait();
            }));
        }
        for (auto& f : futures) {
            const auto out = f.get();
            ASSERT_EQ(out.status(), ProgramTerminalStatus::Completed) << fail_msg(out);
            EXPECT_EQ(chan_val(out, "slice_match"), 1);
            EXPECT_EQ(chan_val(out, "released"), 1);
            EXPECT_EQ(chan_val(out, "info").at("byte_length"), 64);
        }
    }

    // 4. Caller-supplied ProgramInvocation::artifact_arena is visible to pure handle-reading WASM nodes.
    {
        HostBridgeFixture fx;
        auto              pre_arena = std::make_shared<WasmArtifactArena>();
        const auto h_pre = pre_arena->put_bytes({0x41, 0x42, 0x43, 0x44}, WasmArtifactKind::Buffer,
                                                "application/octet-stream", json{{"src", "host"}});

        // Node inspects handle parsed from `"handle":<id>` and emits `{"writes":{"info":<info_json>}}`.
        const auto info_wasm = [] {
            WasmBuilder wb;
            wb.types = {
                {{WasmBuilder::kI32}, {WasmBuilder::kI32}},
                {{WasmBuilder::kI32, WasmBuilder::kI32}, {WasmBuilder::kI64}},
                {{WasmBuilder::kI64, WasmBuilder::kI32, WasmBuilder::kI32}, {WasmBuilder::kI32}},
            };
            wb.imports = {{"neograph_host", "artifact_info", 0x00, 2}};
            wb.globals = {{WasmBuilder::kI32, true, 32768}};
            wb.funcs.push_back(make_bump_alloc_body(0));

            const std::string pref = R"({"writes":{"info":)";
            WasmBuilder::FuncBody run;
            run.type_idx               = 1;
            run.local_i32_count_groups = {9};  // 2..10
            run.local_i64_count_groups = {1};  // 11=handle
            auto& c                    = run.code;
            emit_parse_handle_digits(c, 0, 1, 2, 3, 4, 5, 11);

            push_i32(c, 8192);
            push_lset(c, 7);
            push_i32(c, 1024);
            push_lset(c, 8);
            push_i32(c, static_cast<std::int32_t>(pref.size()));
            push_lset(c, 9);
            emit_memcpy_inline(c, 7, 8, 9, 10);

            push_lget(c, 11);
            push_i32(c, 8192 + static_cast<std::int32_t>(pref.size()));
            push_i32(c, 1024);
            push_call(c, 0);
            push_lset(c, 6);

            push_lget(c, 6);
            push_i32(c, 8192 + static_cast<std::int32_t>(pref.size()));
            c.push_back(0x6A);
            push_i32(c, '}');
            c.insert(c.end(), {0x3A, 0x00, 0x00});
            push_lget(c, 6);
            push_i32(c, 8192 + static_cast<std::int32_t>(pref.size()) + 1);
            c.push_back(0x6A);
            push_i32(c, '}');
            c.insert(c.end(), {0x3A, 0x00, 0x00});

            push_i32(c, 8192);
            push_lset(c, 7);
            push_lget(c, 6);
            push_i32(c, static_cast<std::int32_t>(pref.size() + 2));
            c.push_back(0x6A);
            push_lset(c, 9);
            emit_pack_return_dyn(c, 7, 9);

            wb.funcs.push_back(std::move(run));
            wb.exports       = {{"memory", 0x02, 0}, {"alloc", 0x00, 1}, {"run", 0x00, 2}};
            wb.data_segments = {{1024, pref}};
            return wb.build();
        }();

        json def{{"schema_version", 1},
                 {"name", "main"},
                 {"channels",
                  json{{"art", json{{"reducer", "overwrite"},
                                    {"initial", json{{"handle", h_pre.id}}}}},
                       {"info", json{{"reducer", "overwrite"}, {"initial", json::object()}}}}},
                 {"nodes",
                  json{{"inspector",
                        json{{"type", std::string(CORE_WASM_NODE_NAME)},
                             {"wasm_base64", encode_wasm(info_wasm)},
                             {"reads", json::array({"art"})},
                             {"writes", json::array({"info"})},
                             {"allow_artifact_handles", true}}}}},
                 {"edges", json::array({json{{"from", "__start__"}, {"to", "inspector"}},
                                        json{{"from", "inspector"}, {"to", "__end__"}}})},
                 {"conditional_edges", json::array()}};

        const auto        ver = fx.admit_def(def);
        ProgramInvocation inv{json::object(), host_budget(), "t-pre-arena", {}};
        inv.requested_run_id = "pre-arena-1";
        inv.artifact_arena   = pre_arena;
        const auto outcome   = fx.runtime->start("tenant:runtime", ver, std::move(inv)).wait();
        ASSERT_EQ(outcome.status(), ProgramTerminalStatus::Completed) << fail_msg(outcome);
        EXPECT_EQ(chan_val(outcome, "info").at("handle").get<std::uint64_t>(), h_pre.id);
        EXPECT_EQ(chan_val(outcome, "info").at("byte_length").get<std::uint64_t>(), 4u);
        EXPECT_EQ(chan_val(outcome, "info").at("metadata"), json({{"src", "host"}}));
    }
}

#endif

}  // namespace
