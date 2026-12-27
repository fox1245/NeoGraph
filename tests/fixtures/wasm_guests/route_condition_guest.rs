#![no_std]

use core::panic::PanicInfo;
use neograph_wasm_guest as ng;

ng::define_bump_allocator!(16384);

#[panic_handler]
fn panic(_info: &PanicInfo) -> ! {
    loop {}
}

#[no_mangle]
pub unsafe extern "C" fn condition(in_ptr: i32, in_len: i32) -> i64 {
    let input = ng::input_slice(in_ptr, in_len);
    let handle = match ng::find_json_u64(input, b"image_handle") {
        Some(h) if h > 0 => h,
        _ => return 0,
    };

    let mut info_buf = [0u8; 512];
    let info_len = match ng::artifact_info(handle, &mut info_buf) {
        Ok(n) => n,
        Err(_) => return 0,
    };
    let width = ng::find_json_u64(&info_buf[..info_len], b"width").unwrap_or(0);
    let route = if width >= 8 { "wide" } else { "narrow" };

    let out_ptr = alloc(128);
    if out_ptr == 0 {
        return 0;
    }
    let out_slice = core::slice::from_raw_parts_mut(out_ptr as u32 as usize as *mut u8, 128);
    let mut w = ng::ByteWriter::new(out_slice);
    w.push_str("{\"route\":\"");
    w.push_str(route);
    w.push_str("\"}");
    match w.finish() {
        Some(written) => ng::pack_result(written),
        None => 0,
    }
}
