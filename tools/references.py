"""Maintain shallow, offline-readable checkouts. Never build or run upstream code."""

import argparse
from concurrent.futures import ThreadPoolExecutor
import os
from pathlib import Path
import re
import subprocess

ROOT = Path(__file__).resolve().parents[1] / ".references"


def git(folder: Path, *args: str) -> str:
    result = subprocess.run(
        ["git", "-c", "core.longpaths=true", "-c", "core.hooksPath=NUL" if os.name == "nt"
         else "core.hooksPath=/dev/null", *args],
        cwd=folder, capture_output=True, encoding="utf-8", errors="replace",
        env={**os.environ, "GIT_TERMINAL_PROMPT": "0", "GCM_INTERACTIVE": "Never",
             "GIT_LFS_SKIP_SMUDGE": "1"}, timeout=480,
    )
    if result.returncode:
        raise RuntimeError(result.stderr.strip()[-450:])
    return result.stdout.strip()


def sync(entry: str, offline: bool) -> bool:
    repo, _, branch = entry.partition(" ")
    url = f"https://github.com/{repo}.git"
    path = ROOT / (repo + ("@" + branch if branch else ""))
    try:
        if not path.resolve().is_relative_to(ROOT.resolve()):
            raise RuntimeError("outside cache")
        if not path.exists() and not offline:
            path.parent.mkdir(parents=True, exist_ok=True)
            opts = ["--branch", branch] if branch else []
            git(path.parent, "clone", "--depth=1", "--no-tags", "--single-branch",
                *opts, url, path.name)
        else:
            if not (path / ".git").is_dir() or git(path, "remote", "get-url", "origin") != url:
                raise RuntimeError("missing checkout or unexpected origin")
            if git(path, "status", "--porcelain", "--untracked-files=all"):
                raise RuntimeError("local changes")
            current = git(path, "symbolic-ref", "--short", "HEAD")
            if not offline:
                if not branch:
                    head = git(path, "ls-remote", "--symref", "origin", "HEAD")
                    branch = head.splitlines()[0].split("\t")[0].removeprefix("ref: refs/heads/")
                if current != branch:
                    raise RuntimeError(f"expected {branch}, found {current}")
                git(path, "fetch", "--no-tags", "origin", f"refs/heads/{current}")
                if git(path, "merge-base", "HEAD", "FETCH_HEAD") != git(path, "rev-parse", "HEAD"):
                    raise RuntimeError("local commits or rewritten history")
                git(path, "merge", "--ff-only", "--no-overwrite-ignore", "FETCH_HEAD")
        print("OK", entry, git(path, "log", "-1", "--format=%H %cs"), flush=True)
        return True
    except (OSError, RuntimeError, subprocess.TimeoutExpired) as exc:
        print("ERROR", entry, exc, flush=True)
        return False


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--offline", action="store_true", help="check local copies only")
    parser.add_argument("--only", help="owner/repository")
    options = parser.parse_args()
    entries = Path(__file__).with_name("repositories.txt").read_text(encoding="utf-8").splitlines()
    if len(set(entries)) != len(entries) or any(
        not re.fullmatch(r"[\w-]+/[\w-][\w.-]*( [\w-]+)?", e) for e in entries
    ):
        parser.error("invalid or duplicate repository")
    selected = [e for e in entries if not options.only or e.split()[0] == options.only]
    if not selected:
        parser.error("unknown repository")
    with ThreadPoolExecutor(max_workers=6) as pool:
        results = list(pool.map(lambda e: sync(e, options.offline), selected))
    print(f"{sum(results)}/{len(results)}")
    return int(not all(results))


if __name__ == "__main__":
    raise SystemExit(main())
