#include <neograph/wasm_guest.h>
#include "ops.h"

NEOGRAPH_WASM_DEFINE_BUMP_ALLOCATOR(32768)

static char result[65536];
static char encoded[66000];

// The model selects a numeric slot. Only this compiled operation table can
// name a host import. No model-generated command or path is evaluated.
NEOGRAPH_WASM_EXPORT(run)
int64_t run(int32_t ptr, int32_t size) {
    const char* input = (const char*)(uintptr_t)(uint32_t)ptr;
    uint64_t action;
    if (size <= 0 || !ng_find_json_u64(input, (size_t)size, "action", &action) ||
        action >= sizeof(ops) / sizeof(ops[0])) return 0;
    const char* op = ops[action];
    int32_t bytes = ng_invoke_op_n(cap, ng_strlen(cap), op, ng_strlen(op),
                                   input, size, result, sizeof(result));
    if (bytes <= 0 || bytes >= (int32_t)sizeof(result)) return 0;
    ng_buf out;
    ng_buf_init(&out, encoded, sizeof(encoded));
    ng_buf_append_cstr(&out, "{\"writes\":{\"observation\":");
    result[bytes] = 0;
    ng_buf_append_cstr(&out, result);
    ng_buf_append_cstr(&out, "}}");
    return out.overflow ? 0 : ng_pack_result(out.data, (uint32_t)out.len);
}
