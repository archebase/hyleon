use crate::constants::max_expr_ir_depth;
use crate::expr_ir::validate_decimal128;
use crate::ir_cursor::ByteCursor;
use datafusion::common::ScalarValue;
use datafusion::functions_aggregate::expr_fn::{avg, max, min, sum};
use datafusion::logical_expr::{Expr, Operator};
use datafusion::prelude::{col, lit};
use lance::deps::datafusion;

#[derive(Debug, Clone)]
pub struct ExecIr {
    pub filter_ir: Vec<u8>,
    pub scan_projection: Vec<String>,
    pub groups: Vec<GroupIr>,
    pub aggs: Vec<AggIr>,
    pub order_by: Vec<OrderByIr>,
}

#[derive(Debug, Clone)]
pub struct GroupIr {
    pub output_name: String,
    pub expr: ExprIr,
    pub output_type: Option<OutputTypeHint>,
}

#[derive(Debug, Clone)]
pub struct AggIr {
    pub func: AggFunc,
    pub output_name: String,
    pub args: Vec<ExprIr>,
    pub output_type: Option<OutputTypeHint>,
}

#[derive(Debug, Clone)]
pub struct OrderByIr {
    pub column: String,
    pub asc: bool,
    pub nulls_first: bool,
}

#[derive(Debug, Clone, Copy)]
pub enum AggFunc {
    Sum,
    Count,
    CountStar,
    Min,
    Max,
    Avg,
}

#[derive(Debug, Clone)]
pub enum OutputTypeHint {
    Bool,
    Int64,
    Double,
    Date,
    TimestampUs,
    Utf8,
    Decimal { precision: u8, scale: i8 },
}

#[derive(Debug, Clone)]
pub enum ExprIr {
    ColumnRef(String),
    Literal(LiteralIr),
    Binary {
        op: BinaryOp,
        lhs: Box<Self>,
        rhs: Box<Self>,
    },
    Cast {
        to: OutputTypeHint,
        expr: Box<Self>,
    },
}

#[derive(Debug, Clone)]
pub enum LiteralIr {
    Null,
    Int64(i64),
    Double(f64),
    Bool(bool),
    String(String),
    Decimal128 {
        value: i128,
        precision: u8,
        scale: i8,
    },
}

#[derive(Debug, Clone, Copy)]
pub enum BinaryOp {
    Add,
    Sub,
    Mul,
    Div,
}

pub fn parse_exec_ir_v1(bytes: &[u8]) -> Result<ExecIr, String> {
    let mut c = ByteCursor::new(bytes);
    let magic = c.read_bytes(4)?.to_vec();
    if magic != b"LEX1" {
        return Err("invalid ExecIR magic".to_string());
    }
    let version = c.read_u32()?;
    if version != 1 && version != 2 && version != 3 && version != 4 {
        return Err(format!("unsupported ExecIR version: {version}"));
    }
    let _flags = c.read_u32()?;

    let filter_len = c.read_count()?;
    let filter_end = c.checked_end(filter_len)?;
    let filter_ir = c.take_bytes(filter_end).to_vec();

    let proj_len = c.read_count()?;
    let mut scan_projection = Vec::with_capacity(c.capacity_for(proj_len)?);
    for _ in 0..proj_len {
        scan_projection.push(c.read_string()?);
    }

    let mut groups = Vec::new();
    if version >= 3 {
        let group_len = c.read_count()?;
        groups = Vec::with_capacity(c.capacity_for(group_len)?);
        for _ in 0..group_len {
            let output_name = c.read_string()?;
            let expr = parse_expr_ir(&mut c, 0)?;
            let output_type = Some(parse_output_type_hint(&mut c)?);
            groups.push(GroupIr {
                output_name,
                expr,
                output_type,
            });
        }
    }

    let agg_len = c.read_count()?;
    let mut aggs = Vec::with_capacity(c.capacity_for(agg_len)?);
    for _ in 0..agg_len {
        let func = match c.read_u8()? {
            1 => AggFunc::Sum,
            2 => AggFunc::Count,
            3 => AggFunc::CountStar,
            4 => AggFunc::Min,
            5 => AggFunc::Max,
            6 => AggFunc::Avg,
            v => return Err(format!("invalid AggFunc tag: {v}")),
        };
        let output_name = c.read_string()?;
        let argument_count = c.read_count()?;
        let mut aggregate_arguments = Vec::with_capacity(c.capacity_for(argument_count)?);
        for _ in 0..argument_count {
            aggregate_arguments.push(parse_expr_ir(&mut c, 0)?);
        }
        let output_type = if version >= 2 {
            Some(parse_output_type_hint(&mut c)?)
        } else {
            None
        };
        aggs.push(AggIr {
            func,
            output_name,
            args: aggregate_arguments,
            output_type,
        });
    }

    let mut order_by = Vec::new();
    if version >= 3 {
        let order_len = c.read_count()?;
        order_by = Vec::with_capacity(c.capacity_for(order_len)?);
        for _ in 0..order_len {
            let column = c.read_string()?;
            let asc = c.read_u8()? != 0;
            let nulls_first = c.read_u8()? != 0;
            order_by.push(OrderByIr {
                column,
                asc,
                nulls_first,
            });
        }
    }

    if !c.is_eof() {
        return Err("trailing bytes in ExecIR".to_string());
    }

    Ok(ExecIr {
        filter_ir,
        scan_projection,
        groups,
        aggs,
        order_by,
    })
}

fn parse_output_type_hint(c: &mut ByteCursor<'_>) -> Result<OutputTypeHint, String> {
    match c.read_u8()? {
        1 => Ok(OutputTypeHint::Bool),
        2 => Ok(OutputTypeHint::Int64),
        3 => Ok(OutputTypeHint::Double),
        4 => Ok(OutputTypeHint::Date),
        5 => Ok(OutputTypeHint::TimestampUs),
        6 => Ok(OutputTypeHint::Utf8),
        7 => {
            let precision = c.read_u8()?;
            let scale = validate_decimal128(precision, c.read_u8()?)?;
            Ok(OutputTypeHint::Decimal { precision, scale })
        }
        v => Err(format!("invalid OutputType tag: {v}")),
    }
}

fn parse_expr_ir(c: &mut ByteCursor<'_>, depth: u32) -> Result<ExprIr, String> {
    let limit = max_expr_ir_depth();
    if depth > limit {
        return Err(format!(
            "exec_ir expression nesting depth {depth} exceeds limit {limit}"
        ));
    }
    match c.read_u8()? {
        1 => Ok(ExprIr::ColumnRef(c.read_string()?)),
        2 => {
            let lit_tag = c.read_u8()?;
            let lit = match lit_tag {
                0 => LiteralIr::Null,
                1 => LiteralIr::Int64(c.read_i64()?),
                2 => LiteralIr::Double(c.read_f64()?),
                3 => LiteralIr::Bool(c.read_u8()? != 0),
                4 => LiteralIr::String(c.read_string()?),
                5 => {
                    let precision = c.read_u8()?;
                    let scale = validate_decimal128(precision, c.read_u8()?)?;
                    let bytes = c.read_bytes(16)?;
                    let mut buf = [0u8; 16];
                    buf.copy_from_slice(bytes);
                    let value = i128::from_le_bytes(buf);
                    LiteralIr::Decimal128 {
                        value,
                        precision,
                        scale,
                    }
                }
                v => return Err(format!("invalid Literal tag: {v}")),
            };
            Ok(ExprIr::Literal(lit))
        }
        3 => {
            let op = match c.read_u8()? {
                1 => BinaryOp::Add,
                2 => BinaryOp::Sub,
                3 => BinaryOp::Mul,
                4 => BinaryOp::Div,
                v => return Err(format!("invalid BinaryOp tag: {v}")),
            };
            let lhs = parse_expr_ir(c, depth + 1)?;
            let rhs = parse_expr_ir(c, depth + 1)?;
            Ok(ExprIr::Binary {
                op,
                lhs: Box::new(lhs),
                rhs: Box::new(rhs),
            })
        }
        4 => {
            let to = parse_output_type_hint(c)?;
            let expr = parse_expr_ir(c, depth + 1)?;
            Ok(ExprIr::Cast {
                to,
                expr: Box::new(expr),
            })
        }
        v => Err(format!("invalid ExprIR tag: {v}")),
    }
}

pub fn expr_ir_to_df_expr(expr: &ExprIr) -> Result<Expr, String> {
    match expr {
        ExprIr::ColumnRef(name) => Ok(col(name)),
        ExprIr::Literal(lit_ir) => Ok(lit(literal_ir_to_scalar(lit_ir)?)),
        ExprIr::Binary { op, lhs, rhs } => {
            let lhs = expr_ir_to_df_expr(lhs)?;
            let rhs = expr_ir_to_df_expr(rhs)?;
            let op = match op {
                BinaryOp::Add => Operator::Plus,
                BinaryOp::Sub => Operator::Minus,
                BinaryOp::Mul => Operator::Multiply,
                BinaryOp::Div => Operator::Divide,
            };
            Ok(Expr::BinaryExpr(datafusion::logical_expr::BinaryExpr::new(
                Box::new(lhs),
                op,
                Box::new(rhs),
            )))
        }
        ExprIr::Cast { to, expr } => {
            let dtype = output_type_to_arrow(to)?;
            let child = expr_ir_to_df_expr(expr)?;
            Ok(Expr::Cast(datafusion::logical_expr::Cast::new(
                Box::new(child),
                dtype,
            )))
        }
    }
}

pub fn agg_ir_to_df_expr(agg: &AggIr) -> Result<Expr, String> {
    let base_expr: Expr = match agg.func {
        AggFunc::CountStar => {
            if !agg.args.is_empty() {
                return Err("count_star must have 0 args".to_string());
            }
            datafusion::functions_aggregate::expr_fn::count(lit(ScalarValue::Int64(Some(1))))
        }
        AggFunc::Count => {
            if agg.args.len() != 1 {
                return Err("count must have 1 arg".to_string());
            }
            let arg = expr_ir_to_df_expr(&agg.args[0])?;
            datafusion::functions_aggregate::expr_fn::count(arg)
        }
        AggFunc::Sum => {
            if agg.args.len() != 1 {
                return Err("sum must have 1 arg".to_string());
            }
            let arg = expr_ir_to_df_expr(&agg.args[0])?;
            sum(arg)
        }
        AggFunc::Min => {
            if agg.args.len() != 1 {
                return Err("min must have 1 arg".to_string());
            }
            let arg = expr_ir_to_df_expr(&agg.args[0])?;
            min(arg)
        }
        AggFunc::Max => {
            if agg.args.len() != 1 {
                return Err("max must have 1 arg".to_string());
            }
            let arg = expr_ir_to_df_expr(&agg.args[0])?;
            max(arg)
        }
        AggFunc::Avg => {
            if agg.args.len() != 1 {
                return Err("avg must have 1 arg".to_string());
            }
            let arg = expr_ir_to_df_expr(&agg.args[0])?;
            avg(arg)
        }
    };
    Ok(base_expr.alias(&agg.output_name))
}

#[allow(
    clippy::unnecessary_wraps,
    reason = "kept fallible so every IR-to-DataFusion conversion can use `?` uniformly; no arm \
              actually produces an error, and narrowing the public signature is a cross-crate \
              source change unrelated to the clippy repair"
)]
pub const fn output_type_to_arrow(
    hint: &OutputTypeHint,
) -> Result<arrow::datatypes::DataType, String> {
    use arrow::datatypes::{DataType, TimeUnit};
    match hint {
        OutputTypeHint::Bool => Ok(DataType::Boolean),
        OutputTypeHint::Int64 => Ok(DataType::Int64),
        OutputTypeHint::Double => Ok(DataType::Float64),
        OutputTypeHint::Date => Ok(DataType::Date32),
        OutputTypeHint::TimestampUs => Ok(DataType::Timestamp(TimeUnit::Microsecond, None)),
        OutputTypeHint::Utf8 => Ok(DataType::Utf8),
        OutputTypeHint::Decimal { precision, scale } => {
            Ok(DataType::Decimal128(*precision, *scale))
        }
    }
}

#[allow(
    clippy::unnecessary_wraps,
    reason = "mirrors output_type_to_arrow so both IR conversions stay fallible at their call \
              sites; every arm succeeds today and the signature is shared with the exec FFI path"
)]
fn literal_ir_to_scalar(lit: &LiteralIr) -> Result<ScalarValue, String> {
    match lit {
        LiteralIr::Null => Ok(ScalarValue::Null),
        LiteralIr::Int64(v) => Ok(ScalarValue::Int64(Some(*v))),
        LiteralIr::Double(v) => Ok(ScalarValue::Float64(Some(*v))),
        LiteralIr::Bool(v) => Ok(ScalarValue::Boolean(Some(*v))),
        LiteralIr::String(v) => Ok(ScalarValue::Utf8(Some(v.clone()))),
        LiteralIr::Decimal128 {
            value,
            precision,
            scale,
        } => Ok(ScalarValue::Decimal128(Some(*value), *precision, *scale)),
    }
}

#[cfg(test)]
mod tests {
    use super::*;
    use crate::ir_encode::{push_string, push_u32};

    fn ir_head(version: u32) -> Vec<u8> {
        let mut out = b"LEX1".to_vec();
        out.extend_from_slice(&version.to_le_bytes());
        out.extend_from_slice(&0u32.to_le_bytes());
        out
    }

    #[test]
    fn oversized_projection_count_is_rejected() {
        let mut bytes = ir_head(1);
        push_u32(&mut bytes, 0);
        push_u32(&mut bytes, u32::MAX);
        assert!(parse_exec_ir_v1(&bytes).is_err());
    }

    #[test]
    fn oversized_group_count_is_rejected() {
        let mut bytes = ir_head(3);
        push_u32(&mut bytes, 0);
        push_u32(&mut bytes, 0);
        push_u32(&mut bytes, u32::MAX);
        assert!(parse_exec_ir_v1(&bytes).is_err());
    }

    #[test]
    fn oversized_aggregate_count_is_rejected() {
        let mut bytes = ir_head(1);
        push_u32(&mut bytes, 0);
        push_u32(&mut bytes, 0);
        push_u32(&mut bytes, u32::MAX);
        assert!(parse_exec_ir_v1(&bytes).is_err());
    }

    #[test]
    fn oversized_aggregate_argument_count_is_rejected() {
        let mut bytes = ir_head(1);
        push_u32(&mut bytes, 0);
        push_u32(&mut bytes, 0);
        push_u32(&mut bytes, 1);
        bytes.push(1);
        push_string(&mut bytes, "value");
        push_u32(&mut bytes, u32::MAX);
        assert!(parse_exec_ir_v1(&bytes).is_err());
    }

    #[test]
    fn oversized_order_count_is_rejected() {
        let mut bytes = ir_head(3);
        push_u32(&mut bytes, 0);
        push_u32(&mut bytes, 0);
        push_u32(&mut bytes, 0);
        push_u32(&mut bytes, 0);
        push_u32(&mut bytes, u32::MAX);
        assert!(parse_exec_ir_v1(&bytes).is_err());
    }

    fn nested_cast_exec_ir(nesting: usize) -> Vec<u8> {
        let mut bytes = ir_head(1);
        push_u32(&mut bytes, 0);
        push_u32(&mut bytes, 0);
        push_u32(&mut bytes, 1);
        bytes.push(1);
        push_string(&mut bytes, "value");
        push_u32(&mut bytes, 1);
        for _ in 0..nesting {
            bytes.push(4);
            bytes.push(2);
        }
        bytes.push(1);
        push_string(&mut bytes, "value");
        bytes
    }

    #[test]
    fn overly_deep_expression_nesting_is_rejected() {
        let limit = max_expr_ir_depth();
        let bytes = nested_cast_exec_ir(limit as usize + 1);
        let err = parse_exec_ir_v1(&bytes).unwrap_err();
        assert!(
            err.contains("depth") && err.contains(&limit.to_string()),
            "unexpected error: {err}"
        );
    }

    #[test]
    fn expression_nesting_at_the_limit_is_accepted() {
        let bytes = nested_cast_exec_ir(max_expr_ir_depth() as usize);
        assert!(parse_exec_ir_v1(&bytes).is_ok());
    }

    #[test]
    fn shallow_expression_nesting_is_accepted() {
        let bytes = nested_cast_exec_ir(32);
        assert!(parse_exec_ir_v1(&bytes).is_ok());
    }

    fn column_ref_expr(name: &str) -> Vec<u8> {
        let mut arg = vec![1];
        push_string(&mut arg, name);
        arg
    }

    fn decimal_literal_expr(precision: u8, scale: u8) -> Vec<u8> {
        let mut arg = vec![2, 5, precision, scale];
        arg.extend_from_slice(&0i128.to_le_bytes());
        arg
    }

    fn decimal_output_type(precision: u8, scale: u8) -> Vec<u8> {
        vec![7, precision, scale]
    }

    fn exec_ir_with_aggregate_arg(arg: &[u8], output_type: &[u8]) -> Vec<u8> {
        let mut bytes = ir_head(2);
        push_u32(&mut bytes, 0);
        push_u32(&mut bytes, 0);
        push_u32(&mut bytes, 1);
        bytes.push(1);
        push_string(&mut bytes, "value");
        push_u32(&mut bytes, 1);
        bytes.extend_from_slice(arg);
        bytes.extend_from_slice(output_type);
        bytes
    }

    #[test]
    fn decimal_literal_scale_200_does_not_wrap() {
        let bytes = exec_ir_with_aggregate_arg(&decimal_literal_expr(38, 200), &[1]);
        let err = parse_exec_ir_v1(&bytes).unwrap_err();
        assert!(err.contains("scale"), "unexpected error: {err}");
        assert!(err.contains("200"), "unexpected error: {err}");
    }

    #[test]
    fn decimal_literal_precision_zero_is_rejected() {
        let bytes = exec_ir_with_aggregate_arg(&decimal_literal_expr(0, 0), &[1]);
        let err = parse_exec_ir_v1(&bytes).unwrap_err();
        assert!(err.contains("precision"), "unexpected error: {err}");
    }

    #[test]
    fn decimal_literal_precision_above_max_is_rejected() {
        let bytes = exec_ir_with_aggregate_arg(&decimal_literal_expr(39, 0), &[1]);
        let err = parse_exec_ir_v1(&bytes).unwrap_err();
        assert!(err.contains("precision"), "unexpected error: {err}");
    }

    #[test]
    fn decimal_literal_boundaries_are_accepted() {
        for (precision, scale) in [(38u8, 0u8), (38u8, 38u8)] {
            let bytes = exec_ir_with_aggregate_arg(&decimal_literal_expr(precision, scale), &[1]);
            assert!(
                parse_exec_ir_v1(&bytes).is_ok(),
                "rejected ({precision}, {scale})"
            );
        }
    }

    #[test]
    fn output_type_decimal_scale_200_does_not_wrap() {
        let bytes =
            exec_ir_with_aggregate_arg(&column_ref_expr("value"), &decimal_output_type(38, 200));
        let err = parse_exec_ir_v1(&bytes).unwrap_err();
        assert!(err.contains("scale"), "unexpected error: {err}");
        assert!(err.contains("200"), "unexpected error: {err}");
    }

    #[test]
    fn output_type_decimal_invalid_precision_is_rejected() {
        for precision in [0u8, 39u8] {
            let bytes = exec_ir_with_aggregate_arg(
                &column_ref_expr("value"),
                &decimal_output_type(precision, 0),
            );
            let err = parse_exec_ir_v1(&bytes).unwrap_err();
            assert!(err.contains("precision"), "unexpected error: {err}");
        }
    }

    #[test]
    fn output_type_decimal_boundaries_are_accepted() {
        for (precision, scale) in [(38u8, 0u8), (38u8, 38u8)] {
            let bytes = exec_ir_with_aggregate_arg(
                &column_ref_expr("value"),
                &decimal_output_type(precision, scale),
            );
            assert!(
                parse_exec_ir_v1(&bytes).is_ok(),
                "rejected ({precision}, {scale})"
            );
        }
    }

    #[test]
    fn decimal_output_type_and_literal_keep_their_scale() {
        let hint = OutputTypeHint::Decimal {
            precision: 38,
            scale: 38,
        };
        assert_eq!(
            output_type_to_arrow(&hint).unwrap(),
            arrow::datatypes::DataType::Decimal128(38, 38)
        );
        let literal = LiteralIr::Decimal128 {
            value: 1,
            precision: 38,
            scale: 38,
        };
        assert_eq!(
            literal_ir_to_scalar(&literal).unwrap(),
            ScalarValue::Decimal128(Some(1), 38, 38)
        );
    }
}
