#!/usr/bin/env python3
"""Load a dataset this COPY format wrote with the official LeRobotDataset reader.

The case named on the command line writes /tmp/hyleon_lerobot_v3_loader_check and leaves it there;
this script then opens it through lerobot.datasets.LeRobotDataset and checks that the metadata,
the frame length and the first and last frame values are what the export promised.

Usage: python3 src/physical_ai/export/test/lerobot_v3_loader_check.py
"""

import os
import shutil
import subprocess
from pathlib import Path

ROOT = Path(__file__).resolve().parents[4]
DATASET = Path(os.environ.get("HYLEON_LEROBOT_CHECK_ROOT", "/tmp/hyleon_lerobot_v3_loader_check"))
BINARY = ROOT / "build" / "release" / "hyleon_tests"
CASE = "a lerobot v3.0 dataset the loader check reads"

FIRST_STATE = [1.0, 0.1, 10.0]
LAST_STATE = [8.0, 0.8, 80.0]
FIRST_ACTION = [0.1, 1.0]
FRAMES = 8
TASK = "pick the cube"


def field(container, name):
    """Read a metadata field from a dict (lerobot 0.4.x) or an object (newer snapshots)."""
    if isinstance(container, dict):
        return container[name]
    return getattr(container, name)


def export():
    if not BINARY.exists():
        raise SystemExit(f"no hyleon_tests at {BINARY}: build it first")
    shutil.rmtree(DATASET, ignore_errors=True)
    subprocess.run([str(BINARY), CASE], check=True, cwd=str(ROOT))


def main():
    export()
    try:
        from lerobot.datasets import LeRobotDataset
    except ImportError:
        from lerobot.datasets.lerobot_dataset import LeRobotDataset

    dataset = LeRobotDataset("hyleon/lerobot-v3-check", root=str(DATASET))
    info = dataset.meta.info
    features = field(dataset.meta, "features")
    version = field(info, "codebase_version")
    print("codebase_version:", version)
    print(
        "fps:",
        field(info, "fps"),
        "total_frames:",
        field(info, "total_frames"),
        "total_episodes:",
        field(info, "total_episodes"),
    )
    print("features:", sorted(features))
    if version != "v3.0":
        raise SystemExit(f"info.json declares {version!r}, not v3.0")
    if (field(info, "fps"), field(info, "total_frames"), field(info, "total_episodes")) != (
        30,
        FRAMES,
        1,
    ):
        raise SystemExit(f"info.json counters are wrong: {info!r}")
    expected_features = {
        "observation.state",
        "action",
        "reward",
        "note",
        "frame_seq",
        "episode_index",
        "frame_index",
        "timestamp",
        "index",
        "task_index",
    }
    missing = expected_features - set(features)
    if missing:
        raise SystemExit(f"info.json misses features: {sorted(missing)}")
    if tuple(features["observation.state"]["shape"]) != (3,):
        raise SystemExit("observation.state shape is wrong")
    length = int(dataset.meta.episodes[0]["length"])
    print("episode length:", length)
    if length != FRAMES:
        raise SystemExit("episode length is %d, expected %d" % (length, FRAMES))
    if len(dataset) != FRAMES:
        raise SystemExit("dataset length is %d, expected %d" % (len(dataset), FRAMES))

    first = dataset[0]
    last = dataset[FRAMES - 1]
    print(
        "first frame:",
        {
            key: first[key].tolist() if hasattr(first[key], "tolist") else first[key]
            for key in ("observation.state", "action", "reward", "frame_seq", "task")
        },
    )
    print(
        "last frame:",
        {
            key: last[key].tolist() if hasattr(last[key], "tolist") else last[key]
            for key in ("observation.state", "action", "reward", "frame_seq", "task")
        },
    )
    state = [round(float(value), 6) for value in first["observation.state"].tolist()]
    if state != FIRST_STATE:
        raise SystemExit(f"first observation.state is {state!r}, expected {FIRST_STATE!r}")
    last_state = [round(float(value), 6) for value in last["observation.state"].tolist()]
    if last_state != LAST_STATE:
        raise SystemExit(f"last observation.state is {last_state!r}, expected {LAST_STATE!r}")
    action = [round(float(value), 6) for value in first["action"].tolist()]
    if action != FIRST_ACTION:
        raise SystemExit(f"first action is {action!r}, expected {FIRST_ACTION!r}")
    if first["task"] != TASK:
        raise SystemExit("task is {!r}, expected {!r}".format(first["task"], TASK))
    stats = dataset.meta.stats["observation.state"]
    mean = [round(float(value), 6) for value in stats["mean"].tolist()]
    print("observation.state stats:", {"mean": mean, "count": stats["count"].tolist()})
    if mean != [4.5, 0.45, 45.0]:
        raise SystemExit(f"observation.state stats mean is {mean!r}")
    if int(stats["count"][0]) != FRAMES:
        raise SystemExit("observation.state stats count is {!r}".format(stats["count"]))
    print("PASS: LeRobotDataset read %d frames of %s" % (len(dataset), DATASET))


if __name__ == "__main__":
    try:
        main()
    except subprocess.CalledProcessError as error:
        raise SystemExit(f"the export case failed: {error!r}") from error
