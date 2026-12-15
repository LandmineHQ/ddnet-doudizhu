"""Repository-relative path helpers for the offline Dou Dizhu AI training tools.

Avoids machine-specific paths: training artifacts (teacher weights, PyTorch
checkpoints, temporary counterfactual datasets) default to ``<repo>/ai_work``
or the directory specified by ``DDZ_AI_WORKDIR`` / ``--workdir``.
"""

from __future__ import annotations

import os
import pathlib
from typing import Optional

TOOLS_DIR = pathlib.Path(__file__).resolve().parent
REPO_ROOT = TOOLS_DIR.parents[1]


def resolve_workdir(workdir: Optional[str] = None) -> pathlib.Path:
    if workdir:
        return pathlib.Path(workdir).expanduser().resolve()
    env_dir = os.environ.get("DDZ_AI_WORKDIR", "").strip()
    if env_dir:
        return pathlib.Path(env_dir).expanduser().resolve()
    return REPO_ROOT / "ai_work"


def default_teachers_dir(workdir: Optional[str] = None) -> pathlib.Path:
    return resolve_workdir(workdir) / "teachers"


def default_checkpoints_dir(workdir: Optional[str] = None) -> pathlib.Path:
    return resolve_workdir(workdir) / "checkpoints"


def default_phase2_dir(workdir: Optional[str] = None) -> pathlib.Path:
    return resolve_workdir(workdir) / "phase2"


def default_model_bin() -> pathlib.Path:
    return REPO_ROOT / "data" / "doudizhu_ai.bin"


def default_ref_fixture() -> pathlib.Path:
    return REPO_ROOT / "src" / "test" / "fixtures" / "doudizhu_ai_ref.json"


def find_executable(name: str) -> pathlib.Path:
    """Locate a locally built C++ helper binary inside common CMake build dirs."""
    suffixes = (".exe", "") if os.name == "nt" else ("", ".exe")
    build_dirs = (
        REPO_ROOT / "build-release",
        REPO_ROOT / "build-release" / "Release",
        REPO_ROOT / "build" / "Release",
        REPO_ROOT / "build",
    )
    candidates = []
    for directory in build_dirs:
        for suffix in suffixes:
            path = directory / f"{name}{suffix}"
            candidates.append(path)
            if path.is_file():
                return path
    raise FileNotFoundError(
        f"Executable '{name}' not found; build it first with CMake. Searched: "
        + ", ".join(str(p) for p in candidates)
    )
