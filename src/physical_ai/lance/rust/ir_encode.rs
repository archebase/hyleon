pub fn push_u32(out: &mut Vec<u8>, value: u32) {
    out.extend_from_slice(&value.to_le_bytes());
}

pub fn push_len(out: &mut Vec<u8>, len: usize) {
    push_u32(out, u32::try_from(len).expect("length fits in u32"));
}

pub fn push_string(out: &mut Vec<u8>, value: &str) {
    push_len(out, value.len());
    out.extend_from_slice(value.as_bytes());
}

pub fn push_len_prefixed(out: &mut Vec<u8>, bytes: &[u8]) {
    push_len(out, bytes.len());
    out.extend_from_slice(bytes);
}
