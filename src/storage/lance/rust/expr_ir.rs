use crate::constants::max_expr_ir_depth;
use crate::ir_cursor::ByteCursor;
use arrow::array::types::{validate_decimal_precision_and_scale, DecimalType};
use arrow::datatypes::Decimal128Type;
use datafusion::common::{Column, ScalarValue};
use datafusion::execution::context::SessionContext;
use datafusion::functions::core::getfield::GetFieldFunc;
use datafusion::logical_expr::expr::{BinaryExpr, Case, InList, Like, ScalarFunction};
use datafusion::logical_expr::registry::FunctionRegistry;
use datafusion::logical_expr::{Expr, Operator, ScalarUDF};
use lance::deps::datafusion;
use std::sync::{Arc, OnceLock};

mod literal;

const MAGIC: &[u8; 4] = b"LUE1";

const TAG_COLUMN_REF: u8 = 1;
const TAG_LITERAL: u8 = 2;
const TAG_CAST: u8 = 3;
const TAG_BINARY: u8 = 4;
const TAG_COMPARISON: u8 = 5;
const TAG_CONJUNCTION: u8 = 6;
const TAG_NOT: u8 = 7;
const TAG_SCALAR_FUNCTION: u8 = 8;
const TAG_CASE: u8 = 9;
const TAG_IS_NULL: u8 = 10;
const TAG_IS_NOT_NULL: u8 = 11;
const TAG_IN_LIST: u8 = 12;
const TAG_LIKE: u8 = 13;
const TAG_REGEXP: u8 = 14;

const LIT_NULL: u8 = 0;
const LIT_BOOL: u8 = 1;
const LIT_I64: u8 = 2;
const LIT_U64: u8 = 3;
const LIT_F32: u8 = 4;
const LIT_F64: u8 = 5;
const LIT_STRING: u8 = 6;
const LIT_DATE32: u8 = 7;
const LIT_TIMESTAMP: u8 = 8;
const LIT_DECIMAL128: u8 = 9;
const LIT_LIST: u8 = 10;
const LIT_ARRAY: u8 = 11;
const LIT_STRUCT: u8 = 12;
const LIT_MAP: u8 = 13;

const TYPE_BOOL: u8 = 1;
const TYPE_INT8: u8 = 2;
const TYPE_INT16: u8 = 3;
const TYPE_INT32: u8 = 4;
const TYPE_INT64: u8 = 5;
const TYPE_UINT8: u8 = 6;
const TYPE_UINT16: u8 = 7;
const TYPE_UINT32: u8 = 8;
const TYPE_UINT64: u8 = 9;
const TYPE_FLOAT32: u8 = 10;
const TYPE_FLOAT64: u8 = 11;
const TYPE_VARCHAR: u8 = 12;
const TYPE_DATE32: u8 = 13;
const TYPE_TIMESTAMP: u8 = 14;
const TYPE_DECIMAL128: u8 = 15;
const TYPE_LIST: u8 = 16;
const TYPE_ARRAY: u8 = 17;
const TYPE_STRUCT: u8 = 18;
const TYPE_MAP: u8 = 19;

const TS_UNIT_SECOND: u8 = 0;
const TS_UNIT_MILLISECOND: u8 = 1;
const TS_UNIT_MICROSECOND: u8 = 2;
const TS_UNIT_NANOSECOND: u8 = 3;

const BIN_ADD: u8 = 1;
const BIN_SUB: u8 = 2;
const BIN_MUL: u8 = 3;
const BIN_DIV: u8 = 4;

const CMP_EQ: u8 = 0;
const CMP_NOT_EQ: u8 = 1;
const CMP_LT: u8 = 2;
const CMP_LT_EQ: u8 = 3;
const CMP_GT: u8 = 4;
const CMP_GT_EQ: u8 = 5;
const CMP_DISTINCT_FROM: u8 = 6;
const CMP_NOT_DISTINCT_FROM: u8 = 7;

const CONJ_AND: u8 = 1;
const CONJ_OR: u8 = 2;

const LIKE_FLAG_CASE_INSENSITIVE: u8 = 1;
const LIKE_FLAG_HAS_ESCAPE: u8 = 2;

const REGEXP_MODE_PARTIAL_MATCH: u8 = 0;
const REGEXP_MODE_FULL_MATCH: u8 = 1;

static GETFIELD_UDF: OnceLock<Arc<ScalarUDF>> = OnceLock::new();
static REGEXP_LIKE_UDF: OnceLock<Arc<ScalarUDF>> = OnceLock::new();
static STARTS_WITH_UDF: OnceLock<Arc<ScalarUDF>> = OnceLock::new();
static ENDS_WITH_UDF: OnceLock<Arc<ScalarUDF>> = OnceLock::new();
static CONTAINS_UDF: OnceLock<Arc<ScalarUDF>> = OnceLock::new();
static LOWER_UDF: OnceLock<Arc<ScalarUDF>> = OnceLock::new();
static UPPER_UDF: OnceLock<Arc<ScalarUDF>> = OnceLock::new();

fn getfield_udf() -> Arc<ScalarUDF> {
    GETFIELD_UDF
        .get_or_init(|| Arc::new(ScalarUDF::new_from_impl(GetFieldFunc::default())))
        .clone()
}

fn regexp_like_udf() -> Arc<ScalarUDF> {
    REGEXP_LIKE_UDF
        .get_or_init(datafusion::functions::regex::regexp_like)
        .clone()
}

fn starts_with_udf() -> Arc<ScalarUDF> {
    STARTS_WITH_UDF
        .get_or_init(datafusion::functions::string::starts_with)
        .clone()
}

fn ends_with_udf() -> Arc<ScalarUDF> {
    ENDS_WITH_UDF
        .get_or_init(datafusion::functions::string::ends_with)
        .clone()
}

fn contains_udf() -> Arc<ScalarUDF> {
    CONTAINS_UDF
        .get_or_init(datafusion::functions::string::contains)
        .clone()
}

fn lower_udf() -> Arc<ScalarUDF> {
    LOWER_UDF
        .get_or_init(datafusion::functions::string::lower)
        .clone()
}

fn upper_udf() -> Arc<ScalarUDF> {
    UPPER_UDF
        .get_or_init(datafusion::functions::string::upper)
        .clone()
}

pub fn parse_expr_ir(bytes: &[u8], ctx: Option<&SessionContext>) -> Result<Expr, String> {
    if bytes.len() < MAGIC.len() {
        return Err("expr_ir is too short".to_string());
    }
    if &bytes[..MAGIC.len()] != MAGIC {
        return Err("expr_ir magic mismatch".to_string());
    }

    parse_expr_ir_payload(&bytes[MAGIC.len()..], ctx)
}

pub fn parse_expr_ir_payload(bytes: &[u8], ctx: Option<&SessionContext>) -> Result<Expr, String> {
    let mut cursor = ByteCursor::new(bytes);
    let expr = parse_node(&mut cursor, ctx, 0)?;
    if !cursor.is_eof() {
        return Err("trailing bytes in expr_ir".to_string());
    }
    Ok(expr)
}

fn parse_subexpr(bytes: &[u8], ctx: Option<&SessionContext>, depth: u32) -> Result<Expr, String> {
    let limit = max_expr_ir_depth();
    if depth > limit {
        return Err(format!(
            "expr_ir nesting depth {depth} exceeds limit {limit}"
        ));
    }
    let mut cursor = ByteCursor::new(bytes);
    let expr = parse_node(&mut cursor, ctx, depth)?;
    if !cursor.is_eof() {
        return Err("trailing bytes in expr_ir subexpr".to_string());
    }
    Ok(expr)
}

fn parse_node(
    cursor: &mut ByteCursor<'_>,
    ctx: Option<&SessionContext>,
    depth: u32,
) -> Result<Expr, String> {
    match cursor.read_u8()? {
        TAG_COLUMN_REF => parse_column_ref(cursor),
        TAG_LITERAL => Ok(Expr::Literal(literal::parse_literal(cursor, depth)?, None)),
        TAG_CAST => {
            let data_type = literal::parse_type(cursor, 0)?;
            let child = parse_subexpr(cursor.read_len_prefixed_bytes()?, ctx, depth + 1)?;
            Ok(Expr::Cast(datafusion::logical_expr::Cast::new(
                Box::new(child),
                data_type,
            )))
        }
        TAG_BINARY => {
            let op = match cursor.read_u8()? {
                BIN_ADD => Operator::Plus,
                BIN_SUB => Operator::Minus,
                BIN_MUL => Operator::Multiply,
                BIN_DIV => Operator::Divide,
                other => return Err(format!("invalid expr_ir binary op: {other}")),
            };
            parse_binary_operands(cursor, ctx, depth, op)
        }
        TAG_COMPARISON => {
            let op = match cursor.read_u8()? {
                CMP_EQ => Operator::Eq,
                CMP_NOT_EQ => Operator::NotEq,
                CMP_LT => Operator::Lt,
                CMP_LT_EQ => Operator::LtEq,
                CMP_GT => Operator::Gt,
                CMP_GT_EQ => Operator::GtEq,
                CMP_DISTINCT_FROM => Operator::IsDistinctFrom,
                CMP_NOT_DISTINCT_FROM => Operator::IsNotDistinctFrom,
                other => return Err(format!("invalid expr_ir comparison op: {other}")),
            };
            parse_binary_operands(cursor, ctx, depth, op)
        }
        TAG_CONJUNCTION => parse_conjunction(cursor, ctx, depth),
        TAG_NOT => {
            let child = parse_subexpr(cursor.read_len_prefixed_bytes()?, ctx, depth + 1)?;
            Ok(Expr::Not(Box::new(child)))
        }
        TAG_SCALAR_FUNCTION => parse_scalar_function(cursor, ctx, depth),
        TAG_CASE => parse_case(cursor, ctx, depth),
        TAG_IS_NULL => {
            let child = parse_subexpr(cursor.read_len_prefixed_bytes()?, ctx, depth + 1)?;
            Ok(Expr::IsNull(Box::new(child)))
        }
        TAG_IS_NOT_NULL => {
            let child = parse_subexpr(cursor.read_len_prefixed_bytes()?, ctx, depth + 1)?;
            Ok(Expr::IsNotNull(Box::new(child)))
        }
        TAG_IN_LIST => parse_in_list(cursor, ctx, depth),
        TAG_LIKE => parse_like(cursor, ctx, depth),
        TAG_REGEXP => parse_regexp(cursor, ctx, depth),
        other => Err(format!("invalid expr_ir tag: {other}")),
    }
}

fn parse_binary_operands(
    cursor: &mut ByteCursor<'_>,
    ctx: Option<&SessionContext>,
    depth: u32,
    op: Operator,
) -> Result<Expr, String> {
    let lhs = parse_subexpr(cursor.read_len_prefixed_bytes()?, ctx, depth + 1)?;
    let rhs = parse_subexpr(cursor.read_len_prefixed_bytes()?, ctx, depth + 1)?;
    Ok(Expr::BinaryExpr(BinaryExpr::new(
        Box::new(lhs),
        op,
        Box::new(rhs),
    )))
}

fn parse_subexpr_list(
    cursor: &mut ByteCursor<'_>,
    ctx: Option<&SessionContext>,
    depth: u32,
    count: usize,
) -> Result<Vec<Expr>, String> {
    let mut items = Vec::with_capacity(cursor.capacity_for(count)?);
    for _ in 0..count {
        items.push(parse_subexpr(
            cursor.read_len_prefixed_bytes()?,
            ctx,
            depth + 1,
        )?);
    }
    Ok(items)
}

fn parse_conjunction(
    cursor: &mut ByteCursor<'_>,
    ctx: Option<&SessionContext>,
    depth: u32,
) -> Result<Expr, String> {
    let op = match cursor.read_u8()? {
        CONJ_AND => Operator::And,
        CONJ_OR => Operator::Or,
        other => return Err(format!("invalid expr_ir conjunction op: {other}")),
    };
    let child_count = cursor.read_count()?;
    if child_count == 0 {
        return Err("expr_ir conjunction has no children".to_string());
    }
    let children = parse_subexpr_list(cursor, ctx, depth, child_count)?;
    combine_conjunction_children(children, op)
}

fn parse_scalar_function(
    cursor: &mut ByteCursor<'_>,
    ctx: Option<&SessionContext>,
    depth: u32,
) -> Result<Expr, String> {
    let name = cursor.read_string()?;
    let arg_count = cursor.read_count()?;
    let args = parse_subexpr_list(cursor, ctx, depth, arg_count)?;
    let udf = resolve_scalar_function(&name, ctx)?;
    Ok(Expr::ScalarFunction(ScalarFunction { func: udf, args }))
}

fn parse_case(
    cursor: &mut ByteCursor<'_>,
    ctx: Option<&SessionContext>,
    depth: u32,
) -> Result<Expr, String> {
    let check_count = cursor.read_count()?;
    if check_count == 0 {
        return Err("expr_ir CASE has no branches".to_string());
    }
    let mut checks = Vec::with_capacity(cursor.capacity_for(check_count)?);
    for _ in 0..check_count {
        let when_expr = parse_subexpr(cursor.read_len_prefixed_bytes()?, ctx, depth + 1)?;
        let then_expr = parse_subexpr(cursor.read_len_prefixed_bytes()?, ctx, depth + 1)?;
        checks.push((Box::new(when_expr), Box::new(then_expr)));
    }
    let has_else = cursor.read_u8()? != 0;
    let else_expr = if has_else {
        Some(Box::new(parse_subexpr(
            cursor.read_len_prefixed_bytes()?,
            ctx,
            depth + 1,
        )?))
    } else {
        None
    };
    Ok(Expr::Case(Case::new(None, checks, else_expr)))
}

fn parse_in_list(
    cursor: &mut ByteCursor<'_>,
    ctx: Option<&SessionContext>,
    depth: u32,
) -> Result<Expr, String> {
    let negated = cursor.read_u8()? != 0;
    let expr = parse_subexpr(cursor.read_len_prefixed_bytes()?, ctx, depth + 1)?;
    let item_count = cursor.read_count()?;
    let list = parse_subexpr_list(cursor, ctx, depth, item_count)?;
    Ok(Expr::InList(InList::new(Box::new(expr), list, negated)))
}

fn combine_conjunction_children(children: Vec<Expr>, op: Operator) -> Result<Expr, String> {
    let mut level = children;
    while level.len() > 1 {
        let mut next = Vec::with_capacity(level.len().div_ceil(2));
        let mut pending: Option<Expr> = None;
        for child in level {
            match pending.take() {
                Some(lhs) => next.push(Expr::BinaryExpr(BinaryExpr::new(
                    Box::new(lhs),
                    op,
                    Box::new(child),
                ))),
                None => pending = Some(child),
            }
        }
        if let Some(last) = pending {
            next.push(last);
        }
        level = next;
    }
    level
        .into_iter()
        .next()
        .ok_or_else(|| "expr_ir conjunction has no children".to_string())
}

fn parse_column_ref(cursor: &mut ByteCursor<'_>) -> Result<Expr, String> {
    let segments_len = cursor.read_count()?;
    if segments_len == 0 {
        return Err("expr_ir column ref has no segments".to_string());
    }
    let mut segments = Vec::with_capacity(cursor.capacity_for(segments_len)?);
    for _ in 0..segments_len {
        segments.push(cursor.read_string()?);
    }

    let mut expr = Expr::Column(Column::new_unqualified(segments[0].clone()));
    for segment in segments.into_iter().skip(1) {
        expr = Expr::ScalarFunction(ScalarFunction {
            func: getfield_udf(),
            args: vec![
                std::mem::take(&mut expr),
                Expr::Literal(ScalarValue::Utf8(Some(segment)), None),
            ],
        });
    }
    Ok(expr)
}

fn resolve_scalar_function(
    name: &str,
    ctx: Option<&SessionContext>,
) -> Result<Arc<ScalarUDF>, String> {
    match name {
        "starts_with" => Ok(starts_with_udf()),
        "ends_with" => Ok(ends_with_udf()),
        "contains" => Ok(contains_udf()),
        "lower" => Ok(lower_udf()),
        "upper" => Ok(upper_udf()),
        _ => ctx.map_or_else(
            || Err(format!("resolve udf {name}: registry unavailable")),
            |ctx| {
                ctx.udf(name)
                    .map_err(|e| format!("resolve udf {name}: {e}"))
            },
        ),
    }
}

fn parse_like(
    cursor: &mut ByteCursor<'_>,
    ctx: Option<&SessionContext>,
    depth: u32,
) -> Result<Expr, String> {
    let flags = cursor.read_u8()?;
    let expr = parse_subexpr(cursor.read_len_prefixed_bytes()?, ctx, depth + 1)?;
    let pattern = parse_subexpr(cursor.read_len_prefixed_bytes()?, ctx, depth + 1)?;
    let escape_char = if (flags & LIKE_FLAG_HAS_ESCAPE) != 0 {
        let byte = cursor.read_u8()?;
        if byte != b'\\' {
            return Err(format!(
                "expr ir like: escape byte {byte:#04x} is not the backslash the lance planner accepts"
            ));
        }
        Some(byte as char)
    } else {
        None
    };
    Ok(Expr::Like(Like::new(
        false,
        Box::new(expr),
        Box::new(pattern),
        escape_char,
        (flags & LIKE_FLAG_CASE_INSENSITIVE) != 0,
    )))
}

fn parse_regexp(
    cursor: &mut ByteCursor<'_>,
    ctx: Option<&SessionContext>,
    depth: u32,
) -> Result<Expr, String> {
    let mode = cursor.read_u8()?;
    let has_flags = cursor.read_u8()? != 0;
    let value = parse_subexpr(cursor.read_len_prefixed_bytes()?, ctx, depth + 1)?;
    let mut pattern = parse_subexpr(cursor.read_len_prefixed_bytes()?, ctx, depth + 1)?;
    let normalized_flags = if has_flags {
        let flags_expr = parse_subexpr(cursor.read_len_prefixed_bytes()?, ctx, depth + 1)?;
        let flags_str = match flags_expr {
            Expr::Literal(ScalarValue::Utf8(Some(v)), _) => v,
            other => {
                return Err(format!(
                    "regexp_matches expects a non-null string literal options, got: {other:?}"
                ))
            }
        };

        let mut has_i = false;
        let mut has_s = false;
        for c in flags_str.chars() {
            match c {
                'i' => has_i = true,
                's' => has_s = true,
                ' ' | '\t' | '\n' => {}
                other => return Err(format!("unsupported regexp option: {other}")),
            }
        }

        let mut normalized = String::new();
        if has_i {
            normalized.push('i');
        }
        if has_s {
            normalized.push('s');
        }
        if normalized.is_empty() {
            None
        } else {
            Some(normalized)
        }
    } else {
        None
    };

    if mode == REGEXP_MODE_FULL_MATCH {
        let pattern_str = match &pattern {
            Expr::Literal(ScalarValue::Utf8(Some(v)), _) => v,
            other => {
                return Err(format!(
                    "regexp_full_match expects a non-null string literal pattern, got: {other:?}"
                ))
            }
        };
        pattern = Expr::Literal(
            ScalarValue::Utf8(Some(format!("^(?:{pattern_str})$"))),
            None,
        );
    } else if mode != REGEXP_MODE_PARTIAL_MATCH {
        return Err(format!("invalid expr_ir regexp mode: {mode}"));
    }

    let pattern_str = match &pattern {
        Expr::Literal(ScalarValue::Utf8(Some(v)), _) => v,
        other => {
            return Err(format!(
                "regexp_matches expects a non-null string literal pattern, got: {other:?}"
            ))
        }
    };
    datafusion::functions::regex::compile_regex(pattern_str, normalized_flags.as_deref())
        .map_err(|e| format!("regexp compile failed: {e}"))?;

    let mut args = vec![value, pattern];
    if let Some(flags) = normalized_flags {
        args.push(Expr::Literal(ScalarValue::Utf8(Some(flags)), None));
    }
    Ok(Expr::ScalarFunction(ScalarFunction {
        func: regexp_like_udf(),
        args,
    }))
}

pub fn validate_decimal128(precision: u8, scale: u8) -> Result<i8, String> {
    let scale = i8::try_from(scale).map_err(|_| {
        format!(
            "decimal128 scale {scale} is outside the supported 0..={} range",
            Decimal128Type::MAX_SCALE
        )
    })?;
    validate_decimal_precision_and_scale::<Decimal128Type>(precision, scale)
        .map_err(|e| format!("invalid decimal128 precision {precision}, scale {scale}: {e}"))?;
    Ok(scale)
}

#[cfg(test)]
mod tests {
    use super::*;
    use crate::ir_encode::{push_len, push_string, push_u32};

    #[test]
    fn depth_limit_comes_from_the_shared_header() {
        let header = include_str!(
            "../../../operators/lance/include/duckdb/hyleon/operators/lance/expr_ir.hpp"
        );
        assert!(
            header.contains(&format!(
                "kLanceExprIrMaxNestingDepth = {};",
                max_expr_ir_depth()
            )),
            "the C++ header and the Rust reader disagree on the nesting depth limit"
        );
    }

    fn expr_ir(payload: &[u8]) -> Vec<u8> {
        let mut out = MAGIC.to_vec();
        out.extend_from_slice(payload);
        out
    }

    fn push_null_literal(out: &mut Vec<u8>) {
        out.push(TAG_LITERAL);
        out.push(LIT_NULL);
    }

    fn push_subexpr(out: &mut Vec<u8>, payload: &[u8]) {
        push_len(out, payload.len());
        out.extend_from_slice(payload);
    }

    #[test]
    fn oversized_column_ref_segment_count_is_rejected() {
        let bytes = expr_ir(&[TAG_COLUMN_REF, 0xff, 0xff, 0xff, 0xff]);
        assert!(parse_expr_ir(&bytes, None).is_err());
    }

    #[test]
    fn oversized_scalar_function_argument_count_is_rejected() {
        let mut payload = vec![TAG_SCALAR_FUNCTION];
        push_string(&mut payload, "abs");
        push_u32(&mut payload, u32::MAX);
        assert!(parse_expr_ir(&expr_ir(&payload), None).is_err());
    }

    #[test]
    fn oversized_case_branch_count_is_rejected() {
        let mut payload = vec![TAG_CASE];
        push_u32(&mut payload, u32::MAX);
        assert!(parse_expr_ir(&expr_ir(&payload), None).is_err());
    }

    #[test]
    fn oversized_in_list_item_count_is_rejected() {
        let mut payload = vec![TAG_IN_LIST, 0];
        let mut literal = Vec::new();
        push_null_literal(&mut literal);
        push_subexpr(&mut payload, &literal);
        push_u32(&mut payload, u32::MAX);
        assert!(parse_expr_ir(&expr_ir(&payload), None).is_err());
    }

    fn nested_not_payload(depth: usize) -> Vec<u8> {
        let mut payload = Vec::new();
        push_null_literal(&mut payload);
        for _ in 0..depth {
            let mut outer = vec![TAG_NOT];
            push_subexpr(&mut outer, &payload);
            payload = outer;
        }
        payload
    }

    #[test]
    fn overly_deep_nesting_is_rejected() {
        let limit = max_expr_ir_depth();
        let bytes = expr_ir(&nested_not_payload(limit as usize + 1));
        let err = parse_expr_ir(&bytes, None).unwrap_err();
        assert!(
            err.contains("depth") && err.contains(&limit.to_string()),
            "unexpected error: {err}"
        );
    }

    #[test]
    fn nesting_at_the_limit_is_accepted() {
        let bytes = expr_ir(&nested_not_payload(max_expr_ir_depth() as usize));
        assert!(parse_expr_ir(&bytes, None).is_ok());
    }

    #[test]
    fn shallow_nesting_is_accepted() {
        let bytes = expr_ir(&nested_not_payload(32));
        assert!(parse_expr_ir(&bytes, None).is_ok());
    }

    fn push_decimal_literal(out: &mut Vec<u8>, precision: u8, scale: u8) {
        out.push(TAG_LITERAL);
        out.push(LIT_DECIMAL128);
        out.push(precision);
        out.push(scale);
        out.extend_from_slice(&0i128.to_le_bytes());
    }

    fn decimal_cast_payload(precision: u8, scale: u8) -> Vec<u8> {
        let mut child = Vec::new();
        push_null_literal(&mut child);
        let mut payload = vec![TAG_CAST, TYPE_DECIMAL128, precision, scale];
        push_subexpr(&mut payload, &child);
        payload
    }

    #[test]
    fn decimal_literal_scale_200_does_not_wrap() {
        let mut payload = Vec::new();
        push_decimal_literal(&mut payload, 38, 200);
        let err = parse_expr_ir(&expr_ir(&payload), None).unwrap_err();
        assert!(err.contains("scale"), "unexpected error: {err}");
        assert!(err.contains("200"), "unexpected error: {err}");
    }

    #[test]
    fn decimal_literal_precision_zero_is_rejected() {
        let mut payload = Vec::new();
        push_decimal_literal(&mut payload, 0, 0);
        let err = parse_expr_ir(&expr_ir(&payload), None).unwrap_err();
        assert!(err.contains("precision"), "unexpected error: {err}");
    }

    #[test]
    fn decimal_literal_precision_above_max_is_rejected() {
        let mut payload = Vec::new();
        push_decimal_literal(&mut payload, 39, 0);
        let err = parse_expr_ir(&expr_ir(&payload), None).unwrap_err();
        assert!(err.contains("precision"), "unexpected error: {err}");
    }

    #[test]
    fn decimal_literal_boundaries_are_accepted() {
        for (precision, scale) in [(38u8, 0u8), (38u8, 38u8)] {
            let mut payload = Vec::new();
            push_decimal_literal(&mut payload, precision, scale);
            assert!(
                parse_expr_ir(&expr_ir(&payload), None).is_ok(),
                "rejected ({precision}, {scale})"
            );
        }
    }

    #[test]
    fn decimal_cast_scale_200_does_not_wrap() {
        let err = parse_expr_ir(&expr_ir(&decimal_cast_payload(38, 200)), None).unwrap_err();
        assert!(err.contains("scale"), "unexpected error: {err}");
        assert!(err.contains("200"), "unexpected error: {err}");
    }

    #[test]
    fn decimal_cast_invalid_precision_is_rejected() {
        for precision in [0u8, 39u8] {
            let err =
                parse_expr_ir(&expr_ir(&decimal_cast_payload(precision, 0)), None).unwrap_err();
            assert!(err.contains("precision"), "unexpected error: {err}");
        }
    }

    #[test]
    fn decimal_cast_boundaries_are_accepted() {
        for (precision, scale) in [(38u8, 0u8), (38u8, 38u8)] {
            assert!(
                parse_expr_ir(&expr_ir(&decimal_cast_payload(precision, scale)), None).is_ok(),
                "rejected ({precision}, {scale})"
            );
        }
    }

    fn bool_literal_payload(value: bool) -> Vec<u8> {
        vec![TAG_LITERAL, LIT_BOOL, u8::from(value)]
    }

    fn conjunction_payload(children: &[Vec<u8>], conj: u8) -> Vec<u8> {
        let mut payload = vec![TAG_CONJUNCTION, conj];
        push_len(&mut payload, children.len());
        for child in children {
            push_subexpr(&mut payload, child);
        }
        payload
    }

    fn conjunction_expr(values: &[bool], conj: u8) -> Expr {
        let children: Vec<Vec<u8>> = values.iter().copied().map(bool_literal_payload).collect();
        parse_expr_ir(&expr_ir(&conjunction_payload(&children, conj)), None).unwrap()
    }

    fn binary_expr_depth(expr: &Expr) -> usize {
        match expr {
            Expr::BinaryExpr(binary) => {
                binary_expr_depth(&binary.left).max(binary_expr_depth(&binary.right)) + 1
            }
            _ => 0,
        }
    }

    fn eval_bool(expr: &Expr) -> Option<bool> {
        match expr {
            Expr::Literal(ScalarValue::Boolean(value), _) => *value,
            Expr::Not(inner) => eval_bool(inner).map(|value| !value),
            Expr::BinaryExpr(binary) => {
                let lhs = eval_bool(&binary.left);
                let rhs = eval_bool(&binary.right);
                match binary.op {
                    Operator::And => match (lhs, rhs) {
                        (Some(false), _) | (_, Some(false)) => Some(false),
                        (Some(true), Some(true)) => Some(true),
                        _ => None,
                    },
                    Operator::Or => match (lhs, rhs) {
                        (Some(true), _) | (_, Some(true)) => Some(true),
                        (Some(false), Some(false)) => Some(false),
                        _ => None,
                    },
                    other => panic!("unexpected conjunction operator: {other}"),
                }
            }
            other => panic!("unexpected conjunction operand: {other:?}"),
        }
    }

    #[test]
    fn flat_conjunction_decodes_to_shallow_tree() {
        let children: Vec<Vec<u8>> = (0..4096)
            .map(|index| bool_literal_payload(index % 3 == 0))
            .collect();
        let bytes = expr_ir(&conjunction_payload(&children, CONJ_AND));
        let expr = parse_expr_ir(&bytes, None).unwrap();
        let depth = binary_expr_depth(&expr);
        assert!(depth <= 24, "4096 flat children decoded to depth {depth}");
    }

    #[test]
    fn flat_conjunction_result_is_independent_of_child_order() {
        let values: Vec<bool> = (0..4096).map(|index| index % 5 != 2).collect();
        for (conj, expected) in [
            (CONJ_AND, values.iter().all(|value| *value)),
            (CONJ_OR, values.iter().any(|value| *value)),
        ] {
            let forward = eval_bool(&conjunction_expr(&values, conj));
            assert_eq!(forward, Some(expected), "forward order for conj {conj}");
            let mut reversed = values.clone();
            reversed.reverse();
            assert_eq!(
                eval_bool(&conjunction_expr(&reversed, conj)),
                forward,
                "reversed order for conj {conj}"
            );
            let mut rotated = values.clone();
            rotated.rotate_left(4093);
            assert_eq!(
                eval_bool(&conjunction_expr(&rotated, conj)),
                forward,
                "rotated order for conj {conj}"
            );
        }
    }
}
