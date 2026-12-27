#include <neograph/wasm_guest.h>

NEOGRAPH_WASM_DEFINE_BUMP_ALLOCATOR(16384)

static const char* kVisionCap = "vision.imgproc";

NEOGRAPH_WASM_EXPORT(run)
int64_t run(int32_t in_ptr, int32_t in_len) {
    const char* input = (const char*)(uintptr_t)(uint32_t)in_ptr;
    const size_t n    = in_len > 0 ? (size_t)in_len : 0u;

    uint64_t width  = 8u;
    uint64_t height = 4u;
    uint64_t seed   = 100u;
    uint64_t thresh = 120u;
    (void)ng_find_json_u64(input, n, "width", &width);
    (void)ng_find_json_u64(input, n, "height", &height);
    (void)ng_find_json_u64(input, n, "seed", &seed);
    (void)ng_find_json_u64(input, n, "threshold", &thresh);

    char   args_raw[192];
    ng_buf args;
    ng_buf_init(&args, args_raw, sizeof(args_raw));
    ng_buf_append_cstr(&args, "{\"width\":");
    ng_buf_append_u64(&args, width);
    ng_buf_append_cstr(&args, ",\"height\":");
    ng_buf_append_u64(&args, height);
    ng_buf_append_cstr(&args, ",\"seed\":");
    ng_buf_append_u64(&args, seed);
    ng_buf_append_cstr(&args, "}");
    if (args.overflow) return 0;

    char op_out[512];
    op_out[0] = '\0';
    int32_t created_len =
        ng_invoke_op_n(kVisionCap, ng_strlen(kVisionCap), "create_image", 12u,
                       args.data, args.len, op_out, (int32_t)sizeof(op_out));
    if (created_len <= 0) return 0;

    uint64_t handle = 0;
    if (!ng_find_json_u64(op_out, (size_t)created_len, "handle", &handle) || handle == 0) {
        return 0;
    }

    char    info_buf[512];
    int32_t info_len = ng_artifact_info(handle, info_buf, (int32_t)sizeof(info_buf));
    if (info_len <= 0) return 0;

    uint64_t byte_len = 0;
    (void)ng_find_json_u64(info_buf, (size_t)info_len, "byte_length", &byte_len);

    uint8_t slice_buf[16];
    int32_t read_len = ng_artifact_read_slice(handle, 0u, slice_buf, 4);
    if (read_len < 1) return 0;

    ng_buf thresh_args;
    ng_buf_init(&thresh_args, args_raw, sizeof(args_raw));
    ng_buf_append_cstr(&thresh_args, "{\"handle\":");
    ng_buf_append_u64(&thresh_args, handle);
    ng_buf_append_cstr(&thresh_args, ",\"threshold\":");
    ng_buf_append_u64(&thresh_args, thresh);
    ng_buf_append_cstr(&thresh_args, "}");
    if (thresh_args.overflow) return 0;

    char    thresh_out[512];
    int32_t thresh_len =
        ng_invoke_op_n(kVisionCap, ng_strlen(kVisionCap), "threshold_count", 15u,
                       thresh_args.data, thresh_args.len, thresh_out, (int32_t)sizeof(thresh_out));
    if (thresh_len <= 0) return 0;

    uint64_t count = 0;
    (void)ng_find_json_u64(thresh_out, (size_t)thresh_len, "count", &count);
    int same_ptr_flag = 0;
    (void)ng_find_json_bool(thresh_out, (size_t)thresh_len, "same_ptr", &same_ptr_flag);
    const uint64_t same_ptr = same_ptr_flag ? 1u : 0u;

    char* out_storage = (char*)ng_alloc(512u);
    if (!out_storage) return 0;
    ng_buf out;
    ng_buf_init(&out, out_storage, 512u);
    ng_buf_append_cstr(&out, "{\"writes\":{\"image_handle\":");
    ng_buf_append_u64(&out, handle);
    ng_buf_append_cstr(&out, ",\"byte_length\":");
    ng_buf_append_u64(&out, byte_len);
    ng_buf_append_cstr(&out, ",\"first_byte\":");
    ng_buf_append_u64(&out, (uint64_t)slice_buf[0]);
    ng_buf_append_cstr(&out, ",\"threshold_count\":");
    ng_buf_append_u64(&out, count);
    ng_buf_append_cstr(&out, ",\"same_ptr\":");
    ng_buf_append_cstr(&out, same_ptr ? "true" : "false");
    ng_buf_append_cstr(&out, "}}");
    if (out.overflow) return 0;

    return ng_pack_result(out.data, (uint32_t)out.len);
}
