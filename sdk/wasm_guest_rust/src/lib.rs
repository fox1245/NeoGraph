#![no_std]
//! Freestanding zero-WASI Rust SDK for NeoGraph WASM nodes (`core.wasm_node`)
//! and conditions (`core.wasm_condition`) running under WAMR + `neograph_host`.

pub const ABI_VERSION_V1: u32 = 1;

pub const HOST_OK: i32 = 0;
pub const HOST_ERR_INVALID_ARG: i32 = -1;
pub const HOST_ERR_NOT_FOUND: i32 = -2;
pub const HOST_ERR_ACCESS_DENIED: i32 = -3;
pub const HOST_ERR_BUF_TOO_SMALL: i32 = -4;
pub const HOST_ERR_LIMIT_EXCEEDED: i32 = -5;
pub const HOST_ERR_OP_FAILED: i32 = -6;

pub mod raw {
    #[link(wasm_import_module = "neograph_host")]
    extern "C" {
        pub fn artifact_info(handle_id: i64, out_ptr: i32, out_cap: i32) -> i32;
        pub fn artifact_read_slice(
            handle_id: i64,
            offset: i64,
            out_ptr: i32,
            out_cap: i32,
        ) -> i32;
        pub fn artifact_release(handle_id: i64) -> i32;
        pub fn invoke_op(
            cap_ptr: i32,
            cap_len: i32,
            op_ptr: i32,
            op_len: i32,
            args_ptr: i32,
            args_len: i32,
            out_ptr: i32,
            out_cap: i32,
        ) -> i32;
    }
}

#[inline]
pub fn pack_result(bytes: &[u8]) -> i64 {
    let ptr = if bytes.is_empty() {
        0u64
    } else {
        (bytes.as_ptr() as usize as u32) as u64
    };
    let len = (bytes.len() as u32) as u64;
    ((ptr << 32) | len) as i64
}

/// Convert raw guest `(ptr, len)` arguments from `run`/`condition` into a byte slice.
///
/// # Safety
/// Caller must ensure `ptr` and `len` originate from the NeoGraph WASM host invocation.
#[inline]
pub unsafe fn input_slice<'a>(ptr: i32, len: i32) -> &'a [u8] {
    if len <= 0 || ptr == 0 {
        return &[];
    }
    core::slice::from_raw_parts(ptr as u32 as usize as *const u8, len as usize)
}

#[inline]
pub fn artifact_info(handle_id: u64, out: &mut [u8]) -> Result<usize, i32> {
    let cap = i32::try_from(out.len()).map_err(|_| HOST_ERR_INVALID_ARG)?;
    let rc = unsafe {
        raw::artifact_info(
            handle_id as i64,
            out.as_mut_ptr() as usize as i32,
            cap,
        )
    };
    if rc < 0 {
        Err(rc)
    } else {
        Ok(rc as usize)
    }
}

#[inline]
pub fn artifact_read_slice(
    handle_id: u64,
    offset: u64,
    out: &mut [u8],
) -> Result<usize, i32> {
    let cap = i32::try_from(out.len()).map_err(|_| HOST_ERR_INVALID_ARG)?;
    let rc = unsafe {
        raw::artifact_read_slice(
            handle_id as i64,
            offset as i64,
            out.as_mut_ptr() as usize as i32,
            cap,
        )
    };
    if rc < 0 {
        Err(rc)
    } else {
        Ok(rc as usize)
    }
}

#[inline]
pub fn artifact_release(handle_id: u64) -> Result<(), i32> {
    let rc = unsafe { raw::artifact_release(handle_id as i64) };
    if rc < 0 {
        Err(rc)
    } else {
        Ok(())
    }
}

#[inline]
pub fn invoke_op(
    cap: &str,
    op: &str,
    args_json: &str,
    out: &mut [u8],
) -> Result<usize, i32> {
    let cap_len = i32::try_from(cap.len()).map_err(|_| HOST_ERR_INVALID_ARG)?;
    let op_len = i32::try_from(op.len()).map_err(|_| HOST_ERR_INVALID_ARG)?;
    let args_len = i32::try_from(args_json.len()).map_err(|_| HOST_ERR_INVALID_ARG)?;
    let out_cap = i32::try_from(out.len()).map_err(|_| HOST_ERR_INVALID_ARG)?;
    let rc = unsafe {
        raw::invoke_op(
            cap.as_ptr() as usize as i32,
            cap_len,
            op.as_ptr() as usize as i32,
            op_len,
            args_json.as_ptr() as usize as i32,
            args_len,
            out.as_mut_ptr() as usize as i32,
            out_cap,
        )
    };
    if rc < 0 {
        Err(rc)
    } else {
        Ok(rc as usize)
    }
}

/// Extract an unsigned integer `"key": 1234` from canonical JSON without alloc/std,
/// ignoring escaped string-literal contents and requiring a valid JSON delimiter.
pub fn find_json_u64(json: &[u8], key: &[u8]) -> Option<u64> {
    if key.is_empty() || json.len() < key.len() + 3 {
        return None;
    }
    let mut i = 0usize;
    while i < json.len() {
        if json[i] != b'"' {
            i += 1;
            continue;
        }
        let str_start = i + 1;
        let mut p = str_start;
        let mut has_esc = false;
        while p < json.len() {
            if json[p] == b'\\' {
                has_esc = true;
                p = p.saturating_add(2);
                continue;
            }
            if json[p] == b'"' {
                break;
            }
            p += 1;
        }
        if p >= json.len() {
            return None;
        }
        let mut after = p + 1;
        i = after;
        if has_esc || &json[str_start..p] != key {
            continue;
        }
        while after < json.len() && matches!(json[after], b' ' | b'\t' | b'\n' | b'\r') {
            after += 1;
        }
        if after >= json.len() || json[after] != b':' {
            continue;
        }
        after += 1;
        while after < json.len() && matches!(json[after], b' ' | b'\t' | b'\n' | b'\r') {
            after += 1;
        }
        if after < json.len() && json[after].is_ascii_digit() {
            let mut val = 0u64;
            while after < json.len() && json[after].is_ascii_digit() {
                let d = (json[after] - b'0') as u64;
                val = val.checked_mul(10)?.checked_add(d)?;
                after += 1;
            }
            if after == json.len()
                || matches!(
                    json[after],
                    b',' | b'}' | b']' | b' ' | b'\t' | b'\n' | b'\r'
                )
            {
                return Some(val);
            }
        }
    }
    None
}

pub struct ByteWriter<'a> {
    buf: &'a mut [u8],
    len: usize,
    overflow: bool,
}

impl<'a> ByteWriter<'a> {
    pub fn new(buf: &'a mut [u8]) -> Self {
        Self {
            buf,
            len: 0,
            overflow: false,
        }
    }

    pub fn push_bytes(&mut self, bytes: &[u8]) {
        if self.overflow {
            return;
        }
        match self.len.checked_add(bytes.len()) {
            Some(next) if next <= self.buf.len() => {
                self.buf[self.len..next].copy_from_slice(bytes);
                self.len = next;
            }
            _ => self.overflow = true,
        }
    }

    pub fn push_str(&mut self, s: &str) {
        self.push_bytes(s.as_bytes());
    }

    pub fn push_u64(&mut self, mut v: u64) {
        let mut tmp = [0u8; 20];
        let mut idx = tmp.len();
        loop {
            idx -= 1;
            tmp[idx] = b'0' + (v % 10) as u8;
            v /= 10;
            if v == 0 {
                break;
            }
        }
        self.push_bytes(&tmp[idx..]);
    }

    pub fn finish(&self) -> Option<&[u8]> {
        if self.overflow {
            None
        } else {
            Some(&self.buf[..self.len])
        }
    }
}

/// Defines an 8-byte aligned bump allocator exporting `alloc(i32) -> i32`.
/// Skips offset 0 of the pool so returned guest pointers are always non-zero.
#[macro_export]
macro_rules! define_bump_allocator {
    ($pool_bytes:expr) => {
        const NG_WASM_POOL_BYTES: usize = if ($pool_bytes) < 64 { 64 } else { ($pool_bytes) };

        #[repr(C, align(8))]
        struct NgAlignedPool([u8; NG_WASM_POOL_BYTES]);

        static mut NG_HEAP_POOL: NgAlignedPool = NgAlignedPool([0u8; NG_WASM_POOL_BYTES]);
        static mut NG_HEAP_POS: usize = 8;

        #[no_mangle]
        pub unsafe extern "C" fn alloc(size: i32) -> i32 {
            if size < 0 {
                return 0;
            }
            let req = size as usize;
            let base = (&raw mut NG_HEAP_POOL.0) as *mut u8;
            let aligned = if req == 0 {
                8usize
            } else {
                match req.checked_add(7) {
                    Some(v) => v & !7usize,
                    None => return 0,
                }
            };
            let pos_ptr = &raw mut NG_HEAP_POS;
            let pos = core::ptr::read(pos_ptr);
            match pos.checked_add(aligned) {
                Some(next) if next <= NG_WASM_POOL_BYTES => {
                    core::ptr::write(pos_ptr, next);
                    base.add(pos) as usize as i32
                }
                _ => 0,
            }
        }
    };
}
