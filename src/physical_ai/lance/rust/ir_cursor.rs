pub struct ByteCursor<'a> {
    bytes: &'a [u8],
    pos: usize,
}

impl<'a> ByteCursor<'a> {
    pub const fn new(bytes: &'a [u8]) -> Self {
        Self { bytes, pos: 0 }
    }

    pub const fn is_eof(&self) -> bool {
        self.pos == self.bytes.len()
    }

    pub fn read_u8(&mut self) -> Result<u8, String> {
        let b = *self
            .bytes
            .get(self.pos)
            .ok_or_else(|| "unexpected EOF".to_string())?;
        self.pos += 1;
        Ok(b)
    }

    pub fn read_u32(&mut self) -> Result<u32, String> {
        let mut out = 0u32;
        for i in 0..4 {
            out |= u32::from(self.read_u8()?) << (i * 8);
        }
        Ok(out)
    }

    pub fn read_i32(&mut self) -> Result<i32, String> {
        Ok(i32::from_le_bytes(self.read_bytes(4)?.try_into().unwrap()))
    }

    pub fn read_u64(&mut self) -> Result<u64, String> {
        let mut out = 0u64;
        for i in 0..8 {
            out |= u64::from(self.read_u8()?) << (i * 8);
        }
        Ok(out)
    }

    pub fn read_i64(&mut self) -> Result<i64, String> {
        Ok(i64::from_le_bytes(self.read_bytes(8)?.try_into().unwrap()))
    }

    pub fn read_i128(&mut self) -> Result<i128, String> {
        Ok(i128::from_le_bytes(
            self.read_bytes(16)?.try_into().unwrap(),
        ))
    }

    pub fn read_f32(&mut self) -> Result<f32, String> {
        Ok(f32::from_le_bytes(self.read_bytes(4)?.try_into().unwrap()))
    }

    pub fn read_f64(&mut self) -> Result<f64, String> {
        Ok(f64::from_le_bytes(self.read_bytes(8)?.try_into().unwrap()))
    }

    pub fn checked_end(&self, len: usize) -> Result<usize, String> {
        let end = self
            .pos
            .checked_add(len)
            .ok_or_else(|| "length overflow".to_string())?;
        if end > self.bytes.len() {
            return Err("unexpected EOF".to_string());
        }
        Ok(end)
    }

    pub fn take_bytes(&mut self, end: usize) -> &'a [u8] {
        let slice = &self.bytes[self.pos..end];
        self.pos = end;
        slice
    }

    pub fn read_bytes(&mut self, len: usize) -> Result<&'a [u8], String> {
        let end = self.checked_end(len)?;
        Ok(self.take_bytes(end))
    }

    pub fn read_count(&mut self) -> Result<usize, String> {
        Ok(self.read_u32()? as usize)
    }

    pub fn capacity_for(&self, count: usize) -> Result<usize, String> {
        let end = self.checked_end(count)?;
        Ok(end - self.pos)
    }

    pub fn read_len_prefixed_bytes(&mut self) -> Result<&'a [u8], String> {
        let len = self.read_count()?;
        self.read_bytes(len)
    }

    pub fn read_string(&mut self) -> Result<String, String> {
        let bytes = self.read_len_prefixed_bytes()?;
        let s = std::str::from_utf8(bytes).map_err(|e| format!("utf8: {e}"))?;
        Ok(s.to_string())
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn read_bytes_past_the_end_is_unexpected_eof() {
        let mut c = ByteCursor::new(&[1, 2, 3]);
        c.read_u8().unwrap();
        assert_eq!(c.read_bytes(3).unwrap_err(), "unexpected EOF");
        assert_eq!(c.pos, 1);
    }

    #[test]
    fn read_bytes_length_overflow_is_length_overflow() {
        let mut c = ByteCursor::new(&[1, 2, 3]);
        c.read_u8().unwrap();
        assert_eq!(c.read_bytes(usize::MAX).unwrap_err(), "length overflow");
        assert_eq!(c.pos, 1);
    }

    #[test]
    fn read_bytes_exact_and_empty_requests_are_accepted() {
        let mut c = ByteCursor::new(&[1, 2, 3]);
        assert_eq!(c.read_bytes(0).unwrap(), &[] as &[u8]);
        assert_eq!(c.read_bytes(2).unwrap(), &[1, 2]);
        assert_eq!(c.read_bytes(1).unwrap(), &[3]);
        assert!(c.is_eof());
    }

    #[test]
    fn capacity_for_shares_the_read_bytes_check() {
        let mut c = ByteCursor::new(&[1, 2, 3]);
        c.read_u8().unwrap();
        assert_eq!(c.capacity_for(2).unwrap(), 2);
        assert_eq!(c.capacity_for(3).unwrap_err(), "unexpected EOF");
        assert_eq!(c.capacity_for(usize::MAX).unwrap_err(), "length overflow");
        assert_eq!(c.pos, 1);
    }

    #[test]
    fn read_len_prefixed_bytes_past_the_end_is_unexpected_eof() {
        let mut c = ByteCursor::new(&[4, 0, 0, 0, 1]);
        assert_eq!(c.read_len_prefixed_bytes().unwrap_err(), "unexpected EOF");
        assert_eq!(c.pos, 4);
    }

    #[test]
    fn read_len_prefixed_bytes_prefix_width_is_unexpected_eof() {
        let mut c = ByteCursor::new(&[1, 0, 0]);
        assert_eq!(c.read_len_prefixed_bytes().unwrap_err(), "unexpected EOF");
    }

    #[test]
    fn read_len_prefixed_bytes_declared_length_is_honoured() {
        let mut c = ByteCursor::new(&[2, 0, 0, 0, 7, 8, 9]);
        assert_eq!(c.read_len_prefixed_bytes().unwrap(), &[7, 8]);
        assert_eq!(c.read_bytes(1).unwrap(), &[9]);
    }

    #[test]
    fn read_string_past_the_end_is_unexpected_eof() {
        let mut c = ByteCursor::new(&[3, 0, 0, 0, b'a']);
        assert_eq!(c.read_string().unwrap_err(), "unexpected EOF");
        assert_eq!(c.pos, 4);
    }
}
