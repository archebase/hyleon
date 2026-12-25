const SOURCE_SUFFIX: &str = ".rs:";

fn strip_source_paths(input: &str) -> String {
    let mut out = String::with_capacity(input.len());
    let mut rest = input;
    while let Some(index) = rest.find(SOURCE_SUFFIX) {
        let head = &rest[..index];
        let boundary = head
            .rfind([' ', '(', '"', '\'', '=', ','])
            .map_or(0, |i| i + 1);
        let path = &head[boundary..];
        let name = path.rsplit(['/', '\\']).next().unwrap_or(path);
        out.push_str(&head[..boundary]);
        out.push_str(name);
        rest = &rest[index..];
        let tail = rest;
        let digits = tail[SOURCE_SUFFIX.len()..]
            .find(|c: char| !c.is_ascii_digit())
            .map_or(tail.len() - SOURCE_SUFFIX.len(), |i| i);
        out.push_str(&tail[..SOURCE_SUFFIX.len() + digits]);
        rest = &tail[SOURCE_SUFFIX.len() + digits..];
        if let Some(colon) = rest.strip_prefix(':') {
            let more = colon
                .find(|c: char| !c.is_ascii_digit())
                .unwrap_or(colon.len());
            out.push_str(&rest[..=more]);
            rest = &rest[1 + more..];
        }
    }
    out.push_str(rest);
    out
}

fn strip_codes(input: &str) -> String {
    let mut out = String::with_capacity(input.len());
    let mut rest = input;
    while let Some(index) = rest.find("code=") {
        out.push_str(&rest[..index]);
        let tail = &rest[index + "code=".len()..];
        let digits = tail
            .find(|c: char| !c.is_ascii_digit())
            .unwrap_or(tail.len());
        rest = &tail[digits..];
        if out.ends_with('(') || out.ends_with(", ") {
            if out.ends_with('(') {
                out.pop();
            } else {
                out.truncate(out.len() - 2);
            }
            if let Some(trimmed) = rest.strip_prefix(')') {
                rest = trimmed;
            }
        }
    }
    out.push_str(rest);
    out
}

fn collapse_whitespace(input: &str) -> String {
    let mut out = String::with_capacity(input.len());
    let mut space = false;
    for c in input.chars() {
        if c.is_whitespace() {
            space = true;
            continue;
        }
        if space && !out.is_empty() {
            out.push(' ');
        }
        space = false;
        out.push(c);
    }
    out
}

fn operation_prefix(input: &str) -> Option<(&str, &str)> {
    let colon = input.find(": ")?;
    let prefix = &input[..colon];
    if prefix.is_empty() || prefix.len() > 72 {
        return None;
    }
    if !prefix
        .chars()
        .all(|c| c.is_ascii_lowercase() || c == '_' || c == ' ')
    {
        return None;
    }
    if !prefix.contains('_') && !prefix.contains(' ') {
        return None;
    }
    Some((prefix, &input[colon + 2..]))
}

struct Advice {
    cause: &'static str,
    hint: &'static str,
}

fn classify(input: &str) -> Option<Advice> {
    let lower = input.to_ascii_lowercase();
    let has = |needle: &str| lower.contains(needle);
    if has("offset overflow") {
        return Some(Advice {
            cause:
                "a column chunk in the stored file needs more than the 2 GiB Arrow int32 offset \
                    limit allows, so the column cannot be decoded",
            hint: "rewrite the dataset with max_bytes_per_file <= 512 MiB and max_rows_per_group \
                   <= 1024, for example by re-ingesting the source or compacting a repaired copy",
        });
    }
    if has("resources exhausted")
        || has("additional allocation failed")
        || has("memory pool")
        || has("out of memory")
        || has("memory limit")
    {
        return Some(Advice {
            cause: "the operation needed more memory than the Lance execution pool provides",
            hint:
                "raise LANCE_MEM_POOL_SIZE on the hyleon-server process (for example 2G) and retry",
        });
    }
    if has("permission denied") || has("access denied") || has("forbidden") || has("unauthorized") {
        return Some(Advice {
            cause: "the storage location refused access with the credentials the server has",
            hint: "check the bucket policy and the secret the catalog reads its credentials from",
        });
    }
    if has("not found") || has("notfound") || has("no such file") || has("does not exist") {
        return Some(Advice {
            cause: "the dataset or index the operation names does not exist at that location",
            hint: "check the dataset location and that every name the statement uses is spelled \
                   as the registry records it",
        });
    }
    if has("timed out") || has("timeout") || has("deadline") || has("cancelled") || has("canceled")
    {
        return Some(Advice {
            cause: "the storage operation did not finish before its deadline",
            hint: "retry; if it repeats, check the object store latency and the statement timeout",
        });
    }
    if has("not implemented") || has("not supported") || has("unsupported") {
        return Some(Advice {
            cause: "the engine does not implement this operation for the requested shape",
            hint: "check the statement options; an unsupported option is reported by name above",
        });
    }
    if has("corrupt") || has("invalid") || has("malformed") || has("unexpected end of file") {
        return Some(Advice {
            cause: "the stored dataset or index failed validation while it was read",
            hint: "the dataset needs to be rebuilt from its source; keep the files for diagnosis",
        });
    }
    None
}

pub fn present(raw: &str) -> String {
    let cleaned = collapse_whitespace(&strip_codes(&strip_source_paths(raw)));
    let cleaned = cleaned.trim().trim_end_matches('.').trim();
    if cleaned.is_empty() {
        return "a Lance operation failed without a message.".to_string();
    }
    let (operation, detail) = match operation_prefix(cleaned) {
        Some((operation, detail)) => (Some(operation), detail),
        None => (None, cleaned),
    };
    let advice = classify(detail);
    let cause = advice.as_ref().map_or(detail, |advice| advice.cause);
    let mut out = String::new();
    if let Some(operation) = operation {
        out.push_str(operation);
        out.push_str(": ");
    }
    out.push_str(cause.trim().trim_end_matches('.'));
    if let Some(advice) = advice {
        out.push_str(". hint: ");
        out.push_str(advice.hint);
    }
    out.push('.');
    out
}

#[cfg(test)]
mod tests {
    use super::present;

    #[test]
    fn offset_overflow_drops_the_build_path_and_the_code() {
        let raw = "dataset compact_files: LanceError(Arrow): Offset overflow error: 2249804697, \
                   /opt/release-cache/cargo-home/registry/src/mirrors.ustc.edu.cn-38d0e5eb5da2abae/\
                   lance-encoding-11.0.0/src/encodings/logical/primitive.rs:4367:21 (code=42)";
        let message = present(raw);
        assert!(message.starts_with("dataset compact_files: "), "{message}");
        assert!(message.contains("2 GiB"), "{message}");
        assert!(message.contains("hint: "), "{message}");
        assert!(!message.contains("release-cache"), "{message}");
        assert!(!message.contains("code="), "{message}");
        assert!(!message.contains('\n'), "{message}");
    }

    #[test]
    fn exhausted_memory_pool_reports_the_pool_setting() {
        let raw = "dataset create_index: LanceError(IO): Resources exhausted: Additional \
                   allocation failed for ExternalSorterMerge[0] with top memory consumers \
                   fair(pool_size: 150.0 MB) lance-datafusion-11.0.0/src/chunker.rs:49:46 (code=29)";
        let message = present(raw);
        assert!(message.contains("LANCE_MEM_POOL_SIZE"), "{message}");
        assert!(message.contains("hint: "), "{message}");
        assert!(!message.contains("chunker.rs"), "{message}");
    }

    #[test]
    fn access_denied_is_classified() {
        let raw = "dataset open: LanceError(IO): Permission denied on s3://bucket/table.lance";
        let message = present(raw);
        assert!(message.contains("refused access"), "{message}");
    }

    #[test]
    fn unknown_errors_keep_their_cleaned_sentence() {
        let raw = "Failed to read next Lance RecordBatch";
        assert_eq!(present(raw), "Failed to read next Lance RecordBatch.");
    }

    #[test]
    fn empty_message_has_a_fallback() {
        assert_eq!(
            present("   "),
            "a Lance operation failed without a message."
        );
    }
}
