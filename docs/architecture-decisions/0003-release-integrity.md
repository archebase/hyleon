# 0003: Release integrity and rollback

Status: accepted

Release artifacts are published with a manifest and checksums, and deployment inputs are pinned by immutable digest. A staging candidate is validated before a protected release is promoted.

When a publish or rollout result is unknown, operators stop and reconcile the existing receipt and deployment state before retrying. Rollback uses a previously verified immutable release rather than rebuilding from a moving tag.
