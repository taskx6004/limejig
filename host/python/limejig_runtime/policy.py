"""Load and validate the single LimeSDR Mini V2 acceptance policy."""

from __future__ import annotations

import hashlib
import json
import os
from pathlib import Path
from typing import Any


POLICY_FILENAME = "limesdr-mini-v2-test-policy.json"


class PolicyError(RuntimeError):
    """The acceptance policy is missing or structurally invalid."""


def policy_candidates() -> list[Path]:
    candidates: list[Path] = []
    override = os.environ.get("LIMEJIG_POLICY_PATH", "").strip()
    if override:
        candidates.append(Path(override).expanduser())

    module_path = Path(__file__).resolve()
    if len(module_path.parents) >= 4:
        candidates.append(module_path.parents[3] / "policy" / POLICY_FILENAME)
    candidates.append(Path("/usr/share/limejig/policy") / POLICY_FILENAME)

    unique: list[Path] = []
    for candidate in candidates:
        if candidate not in unique:
            unique.append(candidate)
    return unique


def resolve_policy_path() -> Path:
    for candidate in policy_candidates():
        if candidate.is_file():
            return candidate.resolve()
    searched = ", ".join(str(path) for path in policy_candidates())
    raise PolicyError(f"LimeJig acceptance policy not found; searched: {searched}")


def _window(value: Any, label: str) -> tuple[float, float]:
    if not isinstance(value, dict):
        raise PolicyError(f"{label} must be an object")
    minimum = value.get("min")
    maximum = value.get("max")
    if not isinstance(minimum, int | float) or not isinstance(maximum, int | float):
        raise PolicyError(f"{label} must contain numeric min/max")
    if float(minimum) >= float(maximum):
        raise PolicyError(f"{label} min must be below max")
    return float(minimum), float(maximum)


def validate_policy(policy: dict[str, Any]) -> None:
    if policy.get("schema_version") != 1:
        raise PolicyError("unsupported policy schema_version")
    if not str(policy.get("policy_id") or ""):
        raise PolicyError("policy_id is missing")
    if not str(policy.get("policy_version") or ""):
        raise PolicyError("policy_version is missing")

    tone = policy.get("tone")
    if not isinstance(tone, dict):
        raise PolicyError("tone policy is missing")
    for field in ("expected_mhz", "tolerance_mhz"):
        if not isinstance(tone.get(field), int | float):
            raise PolicyError(f"tone.{field} must be numeric")

    hardware = policy.get("hardware")
    if not isinstance(hardware, dict):
        raise PolicyError("hardware policy is missing")
    for revision in ("5", "7"):
        item = hardware.get(revision)
        if not isinstance(item, dict):
            raise PolicyError(f"hardware.{revision} is missing")
        vctcxo = item.get("vctcxo")
        if not isinstance(vctcxo, dict) or vctcxo.get(
            "legacy_failure_classification"
        ) not in {"fail", "bom_exception"}:
            raise PolicyError(f"hardware.{revision}.vctcxo classification is invalid")
        rf = item.get("rf_loopback")
        if not isinstance(rf, dict):
            raise PolicyError(f"hardware.{revision}.rf_loopback is missing")
        _window(rf.get("tx1_lnah_dbfs"), f"hardware.{revision}.tx1_lnah_dbfs")
        tx2 = rf.get("tx2_lnaw_dbfs")
        _window(tx2, f"hardware.{revision}.tx2_lnaw_dbfs")
        if not isinstance(tx2, dict) or not isinstance(tx2.get("legacy_min"), int | float):
            raise PolicyError(f"hardware.{revision}.tx2_lnaw_dbfs.legacy_min is missing")
        if not isinstance(tx2.get("allowed_outliers"), int):
            raise PolicyError(f"hardware.{revision}.tx2_lnaw_dbfs.allowed_outliers is invalid")
        if not isinstance(tx2.get("outlier_max_deviation_db"), int | float):
            raise PolicyError(
                f"hardware.{revision}.tx2_lnaw_dbfs.outlier_max_deviation_db is invalid"
            )


def load_policy() -> tuple[dict[str, Any], Path]:
    path = resolve_policy_path()
    try:
        policy = json.loads(path.read_text(encoding="utf-8"))
    except (OSError, json.JSONDecodeError) as exc:
        raise PolicyError(f"cannot read acceptance policy {path}: {exc}") from exc
    if not isinstance(policy, dict):
        raise PolicyError("acceptance policy root must be an object")
    validate_policy(policy)
    return policy, path


def acceptance_policy() -> dict[str, Any]:
    policy, _ = load_policy()
    return policy


def hardware_policy(hardware: int) -> dict[str, Any]:
    policy = acceptance_policy()
    item = policy["hardware"].get(str(hardware))
    if not isinstance(item, dict):
        raise PolicyError(f"no acceptance policy for HW{hardware}")
    return item


def rf_window(hardware: int, path_name: str) -> tuple[float, float]:
    item = hardware_policy(hardware)
    return _window(item["rf_loopback"].get(path_name), f"HW{hardware} {path_name}")


def policy_reference() -> dict[str, Any]:
    policy, path = load_policy()
    digest = hashlib.sha256(path.read_bytes()).hexdigest()
    return {
        "policy_id": str(policy["policy_id"]),
        "policy_version": str(policy["policy_version"]),
        "schema_version": int(policy["schema_version"]),
        "sha256": digest,
        "filename": path.name,
    }
