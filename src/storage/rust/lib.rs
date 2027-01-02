#![allow(clippy::missing_safety_doc)]

mod constants;
mod datafusion_stream;
mod error;
mod error_text;
mod exec_ir;
mod expr_ir;
mod ffi;
mod filter_ir;
mod ir_cursor;
#[cfg(test)]
mod ir_encode;
mod runtime;
mod scanner;
