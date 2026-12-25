# Numeric rounding for PGWire integer aggregates

Parameterless `numeric` maps to `DECIMAL(18,3)` in DuckDB. As a result, the PostgreSQL query
`ROUND((SUM(seconds) / 3600.0)::numeric, 2)` may round first to three decimals and then to two:
275,705 seconds becomes 76.59 instead of 76.58. Widening the CAST precision after the floating-point
division alone does not guarantee correct results for large values either.

`numeric_compat.cpp` adapts this bounded expression shape inside PGWire without rewriting the SQL
submitted by the client, changing table fields or modifying synchronized reference results. It handles
only single SELECT statements (including WITH statements ending in SELECT) with:

- `ROUND(<bare numeric/decimal cast>, r)`, where `r` is a literal 0, 1 or 2.
- A cast containing `SUM(<simple column reference>) / <nonzero finite constant with a decimal point>`,
  using either `::numeric` or `CAST`.
- A bound column type of SMALLINT, INTEGER or BIGINT; the type is not guessed from the column name.

The expression uses the same type checks in the same grouping, exact `decimal_division` and a final
DECIMAL `ROUND`. NULL aggregates stay NULL; non-integer values or values outside the provable precision
range raise an error instead of truncating to integer or falling back to floating point. Unmatched
expressions keep their existing behavior, and explicit `numeric(p,s)` is unchanged. This rule is not a
complete emulation of PostgreSQL numeric.

## Precision range

The divisor literal's decimal scale `s0` includes trailing zeros. Normalize its value to
`C × 10^-q`, removing only trailing fractional zeros; `D` is the digit count of `abs(C)`. The internal
working scale is `S=D+r+1`, the numerator width is `W=38-q-S`, and the divisor precision is
`max(D,q)`. For example, `3600.0` gives `s0=1, C=3600, q=0, D=4`; with r=2, the implementation uses
`DECIMAL(31,0)`, `DECIMAL(4,0)` and working scale 7.

The implementation must also ensure that PostgreSQL's own finite-precision division does not change
the final result first. When `s0<S`, set `I=4*(floor((16-S)/4)+1)` and require the quotient's absolute
value to be less than `10^I`; the numerator must also fit `DECIMAL(W,0)`. Thresholds are computed from
decimal integer strings, never through double. For the duration expression above, the strict numerator
range is `-3.6e15 < SUM(seconds) < 3.6e15`. These bounds follow from the two databases' precision
constraints; they are not hard-coded for a report or workspace.

Within this range, intermediate rounding error on both sides is smaller than the distance from the
final non-midpoint value to the rounding boundary, real midpoints are representable at the working
scale, and final rounding on both sides rounds away from zero. When the precision is invalid, the
expression is rejected; a few sample results cannot establish unbounded compatibility.

## Protocol and verification boundary

The return value keeps PostgreSQL NUMERIC OID 1700. Hyleon keeps the typmod description of the
concrete DuckDB DECIMAL, which is `numeric(38,r)` for this expression; PostgreSQL usually reports
typmod -1 for unconstrained expressions. This fix verifies result values, NULL and column aliases; it
does not claim that this metadata difference is gone, and it does not change the existing mapping for
explicit precision.

The existing Catch2 tag `pgwire_catalog_compat` covers lexical forms, grouping, positive and negative
midpoints, types and range branches. The Catch2 tag `pgwire_session` verifies
RowDescription/DataRow on a real Session using the original SQL. Both tags are registered under the
CTest test `pgwire`; verify with `ctest --preset release -R '^pgwire$'`. A release also requires a full
comparison of frozen reports using the fixed writer and reader; a rewritten string or a local sample
is not a substitute.

## Integer aggregate quotients in CTEs

A full projection of the form `SUM(expr) [FILTER (...)] / <integer-valued decimal literal> AS alias`
can preserve an exact quotient during binding. The internal function first inspects the actual result
type of SUM: signed integers and scale-0 DECIMAL take the exact path, while floating-point values and
other types keep the engine's division. It does not infer types from column names, CTE names or report
names, and it does not change the global behavior of converting floating-point values to parameterless
numeric. Explicit precision/scale, parameters and more complex expressions are outside this match.

The exact path requires the numerator and divisor to fit losslessly in 18-digit integers. It chooses
the division scale for each row according to PostgreSQL's base-10000 weight, then calls the native
`decimal_division`; the divisor literal's minimum fractional digits include trailing zeros. The working
result is stored as `DECIMAL(38,20)`, padding trailing zeros only; PostgreSQL's dynamic scale is not
silently replaced with a fixed 20. Quotients that need more than 20 working fractional digits, exceed
integer bounds or cannot satisfy the original minimum scale are rejected explicitly. NULL takes
precedence over the divide-by-zero check. Subsequent parameterless numeric casts of a CTE alias keep
the existing DECIMAL precision.

## Chained rounding of per-unit counts

For the full expression `ROUND((N / D1 / D2)::numeric, r)`, adaptation is considered only when `r` is
0, 1 or 2, `D1` is a nonzero integer-valued decimal literal with at most 8 original fractional digits,
and `D2` is `COUNT(...)` or `NULLIF(COUNT(...),0)`. At runtime, `N` must also be an integer or scale-0
DECIMAL, `abs(N) < 10^12`, `D2` must be a positive integer, and `D1×D2` must fit in 18 digits; the
count bound is checked before multiplication. `N` and the count are each evaluated once from the same
structure value. Values outside these bounds keep the original path; floating-point and decimal values
are not truncated, and types are not inferred for unknown functions or parameters.

Within these bounds, the two PostgreSQL divisions each retain at least `digits(D)+r+2` fractional
digits. The total error is smaller than the minimum distance from a non-midpoint value to the final
round-half boundary, and a real midpoint is already a terminating decimal with at most `r+1` digits
after the first division. The existing exact division implementation can therefore combine the
integer denominators and round once at the end. This rule does not claim to swap two divisions
unboundedly, and it does not change the existing paths for NULL, explicit `numeric(p,s)` or other
divisors.
