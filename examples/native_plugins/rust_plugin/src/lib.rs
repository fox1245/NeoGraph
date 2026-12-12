use std::ffi::c_void;
use std::slice;

const NEOGRAPH_PLUGIN_ABI_V1: u32 = 1;
const NEOGRAPH_PLUGIN_OK: i32 = 0;
const NEOGRAPH_PLUGIN_ERR_UNSUPPORTED_ABI: i32 = 2;
const NEOGRAPH_PLUGIN_NODE_FLAG_INLINE: u32 = 1;

#[repr(C)]
#[derive(Copy, Clone)]
pub struct ByteSpanV1 {
    data: *const u8,
    size: usize,
}

type ReleaseFn = extern "C" fn(*mut c_void, *const u8, usize);

#[repr(C)]
#[derive(Copy, Clone)]
pub struct OwnedBytesV1 {
    data: *const u8,
    size: usize,
    release_userdata: *mut c_void,
    release: Option<ReleaseFn>,
}

#[repr(C)]
pub struct CancellationV1 {
    abi_version: u32,
    struct_size: u32,
    userdata: *mut c_void,
    is_cancel_requested: Option<extern "C" fn(*mut c_void) -> i32>,
}

#[repr(C)]
pub struct NodeRequestV1 {
    abi_version: u32,
    struct_size: u32,
    node_name_utf8: ByteSpanV1,
    state_json: ByteSpanV1,
    context_json: ByteSpanV1,
    cancellation: *const CancellationV1,
}

#[repr(C)]
pub struct NodeDescriptorV1 {
    abi_version: u32,
    struct_size: u32,
    type_name_utf8: ByteSpanV1,
    config_schema_json: ByteSpanV1,
    effects_json: ByteSpanV1,
    flags: u32,
    reserved: u32,
    factory_userdata: *mut c_void,
    create: extern "C" fn(*mut c_void, ByteSpanV1, ByteSpanV1, *mut *mut c_void, *mut OwnedBytesV1) -> i32,
    run: extern "C" fn(*mut c_void, *const NodeRequestV1, *mut OwnedBytesV1, *mut OwnedBytesV1) -> i32,
    destroy: extern "C" fn(*mut c_void),
}

#[repr(C)]
pub struct PluginDescriptorV1 {
    abi_version: u32,
    struct_size: u32,
    plugin_name_utf8: ByteSpanV1,
    plugin_version_utf8: ByteSpanV1,
    plugin_userdata: *mut c_void,
    plugin_destroy: Option<extern "C" fn(*mut c_void)>,
    nodes: *const NodeDescriptorV1,
    node_count: usize,
    tools: *const c_void,
    tool_count: usize,
    program_controls: *const c_void,
    program_control_count: usize,
}

extern "C" fn release_vec(userdata: *mut c_void, data: *const u8, size: usize) {
    let _ = (data, size);
    if !userdata.is_null() {
        unsafe {
            drop(Box::from_raw(userdata as *mut Vec<u8>));
        }
    }
}

fn into_owned(bytes: Vec<u8>) -> OwnedBytesV1 {
    if bytes.is_empty() {
        return OwnedBytesV1 {
            data: std::ptr::null(),
            size: 0,
            release_userdata: std::ptr::null_mut(),
            release: None,
        };
    }
    let len = bytes.len();
    let ptr = bytes.as_ptr();
    let boxed = Box::into_raw(Box::new(bytes)) as *mut c_void;
    OwnedBytesV1 {
        data: ptr,
        size: len,
        release_userdata: boxed,
        release: Some(release_vec),
    }
}

const fn span_str(s: &'static str) -> ByteSpanV1 {
    if s.len() == 0 {
        ByteSpanV1 {
            data: std::ptr::null(),
            size: 0,
        }
    } else {
        ByteSpanV1 {
            data: s.as_ptr(),
            size: s.len(),
        }
    }
}

fn json_escape(input: &str) -> String {
    let mut out = String::with_capacity(input.len() + 8);
    for ch in input.chars() {
        match ch {
            '"' => out.push_str("\\\""),
            '\\' => out.push_str("\\\\"),
            '\x08' => out.push_str("\\b"),
            '\x0c' => out.push_str("\\f"),
            '\n' => out.push_str("\\n"),
            '\r' => out.push_str("\\r"),
            '\t' => out.push_str("\\t"),
            c if (c as u32) < 0x20 => {
                use std::fmt::Write;
                let _ = write!(out, "\\u{:04x}", c as u32);
            }
            c => out.push(c),
        }
    }
    out
}

extern "C" fn rust_node_create(
    _factory_userdata: *mut c_void,
    _node_name: ByteSpanV1,
    _config_json: ByteSpanV1,
    out_instance: *mut *mut c_void,
    _out_error: *mut OwnedBytesV1,
) -> i32 {
    if out_instance.is_null() {
        return 1;
    }
    unsafe {
        *out_instance = std::ptr::null_mut();
    }
    NEOGRAPH_PLUGIN_OK
}

extern "C" fn rust_node_run(
    _instance_userdata: *mut c_void,
    request: *const NodeRequestV1,
    out_response: *mut OwnedBytesV1,
    _out_error: *mut OwnedBytesV1,
) -> i32 {
    let res = std::panic::catch_unwind(std::panic::AssertUnwindSafe(|| {
        if request.is_null() || out_response.is_null() {
            return 1;
        }
        let req = unsafe { &*request };
        if req.abi_version != NEOGRAPH_PLUGIN_ABI_V1
            || (req.struct_size as usize) < std::mem::size_of::<NodeRequestV1>()
        {
            return NEOGRAPH_PLUGIN_ERR_UNSUPPORTED_ABI;
        }
        let name = if req.node_name_utf8.data.is_null() || req.node_name_utf8.size == 0 {
            ""
        } else {
            let raw =
                unsafe { slice::from_raw_parts(req.node_name_utf8.data, req.node_name_utf8.size) };
            std::str::from_utf8(raw).unwrap_or("")
        };
        let body = format!(
            "{{\"writes\":[{{\"channel\":\"output\",\"value\":\"hello from rust plugin: {}\"}}]}}",
            json_escape(name)
        );
        unsafe {
            *out_response = into_owned(body.into_bytes());
        }
        NEOGRAPH_PLUGIN_OK
    }));
    res.unwrap_or(3)
}

extern "C" fn rust_node_destroy(_instance_userdata: *mut c_void) {}

extern "C" fn rust_plugin_destroy(userdata: *mut c_void) {
    let _ = std::panic::catch_unwind(std::panic::AssertUnwindSafe(|| {
        if !userdata.is_null() {
            unsafe {
                drop(Box::from_raw(userdata as *mut [NodeDescriptorV1; 1]));
            }
        }
    }));
}

#[no_mangle]
pub extern "C" fn neograph_plugin_entry_v1(
    abi_version: u32,
    out_descriptor: *mut PluginDescriptorV1,
    out_error: *mut OwnedBytesV1,
) -> i32 {
    let res = std::panic::catch_unwind(std::panic::AssertUnwindSafe(|| {
        if abi_version != NEOGRAPH_PLUGIN_ABI_V1 || out_descriptor.is_null() {
            if !out_error.is_null() {
                unsafe {
                    *out_error = into_owned(b"Unsupported ABI version".to_vec());
                }
            }
            return NEOGRAPH_PLUGIN_ERR_UNSUPPORTED_ABI;
        }

        let nodes = Box::new([NodeDescriptorV1 {
            abi_version: NEOGRAPH_PLUGIN_ABI_V1,
            struct_size: std::mem::size_of::<NodeDescriptorV1>() as u32,
            type_name_utf8: span_str("rust_greet"),
            config_schema_json: span_str("{\"type\":\"object\"}"),
            effects_json: span_str(
                "{\"reads\":[],\"writes\":[\"output\"],\"exports\":[\"output\"]}",
            ),
            flags: NEOGRAPH_PLUGIN_NODE_FLAG_INLINE,
            reserved: 0,
            factory_userdata: std::ptr::null_mut(),
            create: rust_node_create,
            run: rust_node_run,
            destroy: rust_node_destroy,
        }]);
        let nodes_ptr = Box::into_raw(nodes);

        unsafe {
            *out_descriptor = PluginDescriptorV1 {
                abi_version: NEOGRAPH_PLUGIN_ABI_V1,
                struct_size: std::mem::size_of::<PluginDescriptorV1>() as u32,
                plugin_name_utf8: span_str("example.rust_plugin"),
                plugin_version_utf8: span_str("0.1.0"),
                plugin_userdata: nodes_ptr as *mut c_void,
                plugin_destroy: Some(rust_plugin_destroy),
                nodes: nodes_ptr as *const NodeDescriptorV1,
                node_count: 1,
                tools: std::ptr::null(),
                tool_count: 0,
                program_controls: std::ptr::null(),
                program_control_count: 0,
            };
        }
        NEOGRAPH_PLUGIN_OK
    }));
    res.unwrap_or(3)
}
