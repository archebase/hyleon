use std::sync::OnceLock;

pub const DISTANCE_COLUMN: &str = "_distance";
pub const SCORE_COLUMN: &str = "_score";
pub const HYBRID_SCORE_COLUMN: &str = "_hybrid_score";
pub const ROW_ID_COLUMN: &str = "_rowid";

static MAX_EXPR_IR_DEPTH: OnceLock<u32> = OnceLock::new();
static MAX_EXPR_IR_ARRAY_SIZE: OnceLock<u32> = OnceLock::new();

fn header_integer_constant(name: &str) -> Option<i64> {
    include_str!("../../../operators/lance/include/duckdb/hyleon/operators/lance/expr_ir.hpp")
        .lines()
        .find_map(|line| {
            let mut fields = line.split(['=', ';', ',']).map(str::trim);
            let declarator = fields.next()?;
            if declarator.rsplit(char::is_whitespace).next()? != name {
                return None;
            }
            fields.next()?.parse().ok()
        })
}

pub fn max_expr_ir_depth() -> u32 {
    *MAX_EXPR_IR_DEPTH.get_or_init(|| {
        let declared = header_integer_constant("kLanceExprIrMaxNestingDepth");
        u32::try_from(
            declared
                .expect("src/operators/lance/include/duckdb/hyleon/operators/lance/expr_ir.hpp must define kLanceExprIrMaxNestingDepth"),
        )
        .expect("kLanceExprIrMaxNestingDepth has to fit in u32")
    })
}

pub fn max_expr_ir_array_size() -> u32 {
    *MAX_EXPR_IR_ARRAY_SIZE.get_or_init(|| {
        let declared = header_integer_constant("kLanceExprIrMaxArraySize");
        u32::try_from(
            declared.expect("src/operators/lance/include/duckdb/hyleon/operators/lance/expr_ir.hpp must define kLanceExprIrMaxArraySize"),
        )
        .expect("kLanceExprIrMaxArraySize has to fit in u32")
    })
}
