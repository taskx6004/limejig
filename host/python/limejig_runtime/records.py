"""Crash-safe, provenance-stamped LimeJig JSON result records."""

from __future__ import annotations

import argparse
import datetime as dt
import json
import os
from pathlib import Path
import platform
import subprocess
import tempfile
from typing import Any

from .policy import acceptance_policy, policy_reference


RECORD_SCHEMA = "limejig.result/v1"
RECORD_SCHEMA_VERSION = 1
RECORD_WRITER_VERSION = 1
BUILD_PROVENANCE_PATH = Path("/usr/share/limejig/build-provenance.json")


def _source_root() -> Path | None:
    module_path = Path(__file__).resolve()
    if len(module_path.parents) < 4:
        return None
    candidate = module_path.parents[3]
    return candidate if (candidate / ".git").exists() else None


def _git_commit() -> str:
    override = os.environ.get("LIMEJIG_SOURCE_COMMIT", "").strip()
    if override:
        return override
    root = _source_root()
    if root is None:
        return ""
    completed = subprocess.run(
        ["git", "-C", str(root), "rev-parse", "HEAD"],
        check=False,
        text=True,
        capture_output=True,
        timeout=2,
    )
    return completed.stdout.strip() if completed.returncode == 0 else ""


def build_provenance() -> dict[str, Any]:
    if BUILD_PROVENANCE_PATH.is_file():
        try:
            value = json.loads(BUILD_PROVENANCE_PATH.read_text(encoding="utf-8"))
            if isinstance(value, dict):
                return value
        except (OSError, json.JSONDecodeError):
            pass
    return {
        "source_commit": _git_commit(),
        "package_version": os.environ.get("LIMEJIG_PACKAGE_VERSION", "source-tree"),
        "build_id": os.environ.get("LIMEJIG_BUILD_ID", "source-tree"),
    }


def finalize_summary(payload: dict[str, Any], *, tool_name: str) -> dict[str, Any]:
    summary = dict(payload)
    summary["record_schema"] = RECORD_SCHEMA
    summary["record_schema_version"] = RECORD_SCHEMA_VERSION
    summary["record_complete"] = True
    summary["created_at_utc"] = dt.datetime.now(dt.UTC).isoformat(timespec="milliseconds")
    summary["tool"] = {
        "name": tool_name,
        "record_writer_version": RECORD_WRITER_VERSION,
    }
    summary["provenance"] = {
        "policy": policy_reference(),
        "build": build_provenance(),
        "host": {
            "hostname": platform.node(),
            "machine": platform.machine(),
            "python": platform.python_version(),
        },
    }
    pico_test_info = str(payload.get("pico_test_info") or "").strip()
    if pico_test_info:
        summary["provenance"]["rp2040"] = {"test_info": pico_test_info}
    return summary


def atomic_write_json(
    path: Path,
    payload: dict[str, Any],
    *,
    sort_keys: bool = False,
    file_mode: int | None = None,
) -> None:
    path = Path(path)
    path.parent.mkdir(parents=True, exist_ok=True)
    temporary_path: Path | None = None
    try:
        with tempfile.NamedTemporaryFile(
            mode="w",
            encoding="utf-8",
            dir=path.parent,
            prefix=f".{path.name}.",
            suffix=".tmp",
            delete=False,
        ) as handle:
            temporary_path = Path(handle.name)
            if file_mode is not None:
                os.fchmod(handle.fileno(), file_mode)
            json.dump(payload, handle, indent=2, sort_keys=sort_keys)
            handle.write("\n")
            handle.flush()
            os.fsync(handle.fileno())
        os.replace(temporary_path, path)
        temporary_path = None
        directory_fd = os.open(path.parent, os.O_RDONLY | getattr(os, "O_DIRECTORY", 0))
        try:
            os.fsync(directory_fd)
        finally:
            os.close(directory_fd)
    finally:
        if temporary_path is not None:
            temporary_path.unlink(missing_ok=True)


def write_summary_json(
    path: Path,
    payload: dict[str, Any],
    *,
    tool_name: str,
    sort_keys: bool = False,
) -> dict[str, Any]:
    summary = finalize_summary(payload, tool_name=tool_name)
    atomic_write_json(path, summary, sort_keys=sort_keys)
    return summary


def validate_result_contract(summary: dict[str, Any]) -> None:
    if summary.get("record_schema") != RECORD_SCHEMA:
        raise ValueError("record_schema mismatch")
    if summary.get("record_schema_version") != RECORD_SCHEMA_VERSION:
        raise ValueError("record_schema_version mismatch")
    if summary.get("record_complete") is not True:
        raise ValueError("record is not complete")
    if not str(summary.get("created_at_utc") or ""):
        raise ValueError("created_at_utc is missing")
    if not isinstance(summary.get("tool"), dict):
        raise ValueError("tool provenance is missing")
    provenance = summary.get("provenance")
    if not isinstance(provenance, dict):
        raise ValueError("provenance is missing")
    policy = provenance.get("policy")
    if not isinstance(policy, dict) or len(str(policy.get("sha256") or "")) != 64:
        raise ValueError("policy hash is missing")


def self_test() -> None:
    acceptance_policy()
    with tempfile.TemporaryDirectory(prefix="limejig-record-test-") as directory:
        path = Path(directory) / "summary.json"
        first = write_summary_json(path, {"status": "pass", "sequence": 1}, tool_name="self-test")
        validate_result_contract(first)
        first_bytes = path.read_bytes()
        second = write_summary_json(path, {"status": "warn", "sequence": 2}, tool_name="self-test")
        validate_result_contract(second)
        loaded = json.loads(path.read_text(encoding="utf-8"))
        if loaded.get("sequence") != 2 or loaded.get("record_complete") is not True:
            raise AssertionError("atomic replacement did not publish the second complete record")
        if first_bytes == path.read_bytes():
            raise AssertionError("atomic replacement did not change the record")
        leftovers = list(path.parent.glob(f".{path.name}.*.tmp"))
        if leftovers:
            raise AssertionError(f"temporary records leaked: {leftovers}")


def main() -> int:
    parser = argparse.ArgumentParser()
    parser.add_argument("--self-test", action="store_true")
    args = parser.parse_args()
    if args.self_test:
        self_test()
        print("limejig result-record self-test ok")
        return 0
    parser.error("--self-test is required")
    return 2


if __name__ == "__main__":
    raise SystemExit(main())
