use std::collections::{HashMap, HashSet};

use crate::error::ErrorCode;

use super::util::{FfiError, FfiResult};

const RANGE_START_LABEL: &str = "invalid internal memwal range start";
const RANGE_END_LABEL: &str = "invalid internal memwal range end";
const INTERNAL_SSTABLE_LABEL: &str = "invalid internal memwal sstable generation";
const ARTIFACT_SSTABLE_LABEL: &str = "invalid sstable generation";

#[derive(Default)]
pub(super) struct VisibleMemWalRanges {
    pub(super) ranges: Vec<(String, u64, u64)>,
    pub(super) sstables: HashSet<(String, u64)>,
}

pub(super) fn parse_visible_ranges(raw: &str) -> FfiResult<VisibleMemWalRanges> {
    let mut parsed = VisibleMemWalRanges::default();
    for row in raw.split('~').filter(|row| !row.trim().is_empty()) {
        let (ranges_part, sstables_part) = split_visibility_row(row);
        for item in ranges_part
            .split(';')
            .filter(|item| !item.trim().is_empty())
        {
            let (shard, start, end) = parse_range_entry(item)?;
            parsed.ranges.push((shard, start, end));
        }
        for item in sstables_part
            .split(';')
            .filter(|item| !item.trim().is_empty())
        {
            let (shard, generation) = parse_sstable_entry(item, INTERNAL_SSTABLE_LABEL)?;
            parsed.sstables.insert((shard, generation));
        }
    }
    Ok(parsed)
}

pub(super) fn parse_visible_sstables_by_shard(
    artifacts: &str,
) -> FfiResult<HashMap<String, HashSet<u64>>> {
    let mut by_shard: HashMap<String, HashSet<u64>> = HashMap::new();
    for row in artifacts.split('~').filter(|row| !row.trim().is_empty()) {
        let Some((_, sstables_part)) = row.split_once('|') else {
            continue;
        };
        for item in sstables_part
            .split(';')
            .filter(|item| !item.trim().is_empty())
        {
            let (shard, generation) = parse_sstable_entry(item, ARTIFACT_SSTABLE_LABEL)?;
            by_shard.entry(shard).or_default().insert(generation);
        }
    }
    Ok(by_shard)
}

fn split_visibility_row(row: &str) -> (&str, &str) {
    row.split_once('|').unwrap_or((row, ""))
}

fn parse_range_entry(item: &str) -> FfiResult<(String, u64, u64)> {
    let mut parts = item.split(',');
    let shard = field(parts.next()).to_string();
    let start = parse_number(field(parts.next()), RANGE_START_LABEL)?;
    let end = parse_number(field(parts.next()), RANGE_END_LABEL)?;
    Ok((shard, start, end))
}

fn parse_sstable_entry(item: &str, label: &str) -> FfiResult<(String, u64)> {
    let mut parts = item.split(',');
    let shard = field(parts.next()).to_string();
    let generation = parse_number(field(parts.next()), label)?;
    Ok((shard, generation))
}

fn field(value: Option<&str>) -> &str {
    value.unwrap_or_default().trim()
}

fn parse_number(text: &str, what: &str) -> FfiResult<u64> {
    text.parse::<u64>()
        .map_err(|err| FfiError::new(ErrorCode::InvalidArgument, format!("{what}: {err}")))
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn parses_ranges_and_sstables_from_one_row() {
        let parsed = parse_visible_ranges("s0,1,4;s0,6,9|s0,2;s1,7").unwrap();
        assert_eq!(
            parsed.ranges,
            vec![("s0".to_string(), 1, 4), ("s0".to_string(), 6, 9)]
        );
        assert_eq!(
            parsed.sstables,
            HashSet::from([("s0".to_string(), 2), ("s1".to_string(), 7)])
        );
    }

    #[test]
    fn joins_rows_with_tilde_and_accepts_a_row_without_a_pipe() {
        let parsed = parse_visible_ranges("s0,1,2~s1,3,4|").unwrap();
        assert_eq!(
            parsed.ranges,
            vec![("s0".to_string(), 1, 2), ("s1".to_string(), 3, 4)]
        );
        assert!(parsed.sstables.is_empty());
    }

    #[test]
    fn rejects_a_malformed_range_bound() {
        let err = parse_visible_ranges("s0,x,4|").err().unwrap();
        assert!(matches!(err.code, ErrorCode::InvalidArgument));
        assert!(err
            .message
            .starts_with("invalid internal memwal range start:"));
    }

    #[test]
    fn groups_sstable_artifacts_by_shard() {
        let by_shard = parse_visible_sstables_by_shard("s0,1,2|s0,2;s1,7~|s0,3").unwrap();
        assert_eq!(by_shard.get("s0"), Some(&HashSet::from([2_u64, 3])));
        assert_eq!(by_shard.get("s1"), Some(&HashSet::from([7_u64])));
    }

    #[test]
    fn skips_rows_without_a_pipe_in_sstable_artifacts() {
        let by_shard = parse_visible_sstables_by_shard("s0,1,2~s1").unwrap();
        assert!(by_shard.is_empty());
    }

    #[test]
    fn rejects_a_malformed_sstable_generation_with_the_artifact_label() {
        let err = parse_visible_sstables_by_shard("|s0,x").err().unwrap();
        assert!(err.message.starts_with("invalid sstable generation:"));
    }
}
