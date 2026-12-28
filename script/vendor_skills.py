#!/usr/bin/env python3
"""Verify pinned review skills offline, report upstream drift, or bump from a checkout."""

import argparse
from datetime import UTC, datetime
import hashlib
import json
import os
from pathlib import Path
import re
import shutil
import signal
import subprocess
import sys
import tempfile
import time
from typing import TypedDict

ROOT = Path(__file__).resolve().parents[1]
NETWORK_TIMEOUT = 15


class Manifest(TypedDict):
    repo: str
    branch: str
    commit: str
    commit_date: str
    vendored_date: str
    vendored: dict[str, dict[str, str]]
    excluded: dict[str, str]
    excluded_trees: dict[str, str]


class SkillsError(Exception):
    """Invalid manifest, source checkout, or local tool operation."""


def git(checkout: Path | str, *args: str, timeout: float | None = None) -> str:
    command = ["git", "-C", str(checkout), *args]
    with subprocess.Popen(
        command,
        stdout=subprocess.PIPE,
        stderr=subprocess.PIPE,
        text=True,
        start_new_session=True,
        env={**os.environ, "GIT_TERMINAL_PROMPT": "0", "GIT_OPTIONAL_LOCKS": "0"},
    ) as process:
        try:
            stdout, stderr = process.communicate(timeout=timeout)
        except subprocess.TimeoutExpired:
            # Git transport helpers inherit the group; kill them too so their
            # pipe handles cannot keep communicate() alive beyond the deadline.
            os.killpg(process.pid, signal.SIGKILL)
            process.communicate()
            raise
        if process.returncode:
            raise subprocess.CalledProcessError(
                process.returncode, command, stdout, stderr
            )
        return stdout.strip()


def valid_name(value: object) -> bool:
    return isinstance(value, str) and bool(
        re.fullmatch(r"[a-z0-9]+(?:-[a-z0-9]+)*", value)
    )


def load_manifest(root: Path, *, allow_incomplete: bool = False) -> Manifest:
    manifest: Manifest = json.loads(
        (root / ".agents/upstream.json").read_text(encoding="utf-8")
    )
    if not isinstance(manifest, dict):
        raise SkillsError(".agents/upstream.json: expected an object")
    for key in ("repo", "branch", "commit", "commit_date", "vendored_date"):
        if not isinstance(manifest.get(key), str) or not manifest[key]:
            raise SkillsError(f".agents/upstream.json: invalid {key}")
    if not re.fullmatch(r"[0-9a-f]{40}", manifest["commit"]):
        raise SkillsError(".agents/upstream.json: invalid commit")
    for key in ("vendored", "excluded", "excluded_trees"):
        if not isinstance(manifest.get(key), dict) or (
            not manifest[key] and not (key == "excluded_trees" and allow_incomplete)
        ):
            raise SkillsError(f".agents/upstream.json: invalid {key}")
        if any(not valid_name(name) for name in manifest[key]):
            raise SkillsError(f".agents/upstream.json: invalid skill name in {key}")
    if set(manifest["vendored"]) & set(manifest["excluded"]):
        raise SkillsError(".agents/upstream.json: overlapping classifications")
    tree_names = set(manifest["excluded_trees"])
    excluded_names = set(manifest["excluded"])
    if tree_names - excluded_names or (
        not allow_incomplete and tree_names != excluded_names
    ):
        raise SkillsError(
            ".agents/upstream.json: excluded tree hashes missing or extra"
        )
    for name, hashes in manifest["vendored"].items():
        if not isinstance(hashes, dict) or (
            "SKILL.md" not in hashes and not (allow_incomplete and not hashes)
        ):
            raise SkillsError(f".agents/upstream.json: invalid file map for {name}")
        for path, digest in hashes.items():
            if (
                not isinstance(path, str)
                or not path
                or Path(path).is_absolute()
                or ".." in Path(path).parts
                or not isinstance(digest, str)
                or not re.fullmatch(r"[0-9a-f]{64}", digest)
            ):
                raise SkillsError(
                    f".agents/upstream.json: invalid path/hash {name}/{path}"
                )
    for name, reason in manifest["excluded"].items():
        if not isinstance(reason, str) or not reason.strip():
            raise SkillsError(
                f".agents/upstream.json: missing exclusion reason for {name}"
            )
        if allow_incomplete and name not in manifest["excluded_trees"]:
            continue
        digest = manifest["excluded_trees"][name]
        if not isinstance(digest, str) or not re.fullmatch(r"[0-9a-f]{40}", digest):
            raise SkillsError(
                f".agents/upstream.json: invalid excluded tree for {name}"
            )
    return manifest


def file_hashes(directory: Path) -> dict[str, str]:
    if directory.is_symlink() or not directory.is_dir():
        raise SkillsError(f"{directory}: missing directory or unexpected symlink")
    result = {}
    for path in sorted(directory.rglob("*")):
        if path.is_symlink():
            raise SkillsError(f"{path}: unexpected symlink")
        if path.is_file():
            # Finder metadata is ignored by Git and is not part of a skill.
            if path.name == ".DS_Store":
                continue
            result[path.relative_to(directory).as_posix()] = hashlib.sha256(
                path.read_bytes()
            ).hexdigest()
    return result


def verify(root: Path, manifest: Manifest) -> bool:
    skills = root / ".agents/skills"
    findings = []
    for name, expected in manifest["vendored"].items():
        directory = skills / name
        if not directory.is_dir() or directory.is_symlink():
            findings.append(
                f".agents/skills/{name}: missing directory or unexpected symlink"
            )
            continue
        actual = file_hashes(directory)
        for path in sorted(expected.keys() | actual.keys()):
            if expected.get(path) != actual.get(path):
                state = (
                    "added"
                    if path not in expected
                    else "missing"
                    if path not in actual
                    else "changed"
                )
                findings.append(f".agents/skills/{name}/{path}: {state}")
    for path in sorted(skills.iterdir()):
        if not path.is_dir():
            continue
        if path.name in manifest["excluded"]:
            findings.append(f".agents/skills/{path.name}: excluded skill present")
        elif (
            path.name not in manifest["vendored"]
            and not path.name.startswith("espcars-")
            and path.name != "ki-ping"  # KI-Ping-Methode, copied from its package
        ):
            findings.append(f".agents/skills/{path.name}: unclassified local entry")
    for finding in findings:
        print(finding)
    print(f"verify: {len(findings)} findings")
    return bool(findings)


def upstream_skills(checkout: Path) -> set[str]:
    skills = checkout / ".agents/skills"
    if not skills.exists():
        return set()
    if skills.is_symlink():
        raise SkillsError(f"{skills}: unexpected symlink")
    return {path.name for path in skills.iterdir() if path.is_dir()}


def tree_hash(checkout: Path, commit: str, name: str) -> str:
    return git(checkout, "rev-parse", f"{commit}:.agents/skills/{name}")


def is_transport_failure(error: subprocess.CalledProcessError) -> bool:
    """Only unavailable remote data is advisory; local Git/tool errors block."""
    return bool(
        re.search(
            r"does not exist|does not appear to be a git repository|"
            r"could not read from remote|could not resolve|unable to access|"
            r"failed to connect|connection|network|remote end hung up|early eof|"
            r"cannot fetch|could not fetch|fetch-pack",
            error.stderr or "",
            re.IGNORECASE,
        )
    )


def drift(manifest: Manifest, upstream: str, branch: str) -> int:
    # The deadline covers clone + sparse checkout + checkout, not each command.
    if os.environ.get("ESPCARS_SKILLS_OFFLINE") == "1" and not Path(upstream).exists():
        print("drift: skipped (ESPCARS_SKILLS_OFFLINE=1; network unavailable)")
        return 0
    deadline = time.monotonic() + NETWORK_TIMEOUT
    with tempfile.TemporaryDirectory(prefix="espcars-skills-") as temporary:
        checkout = Path(temporary) / "upstream"
        try:
            git(
                temporary,
                "clone",
                "--depth=1",
                "--filter=blob:none",
                "--sparse",
                "--no-checkout",
                "--single-branch",
                "--branch",
                branch,
                "--",
                upstream,
                str(checkout),
                timeout=max(0.001, deadline - time.monotonic()),
            )
        except subprocess.CalledProcessError as error:
            if not is_transport_failure(error):
                raise
            print(f"drift: skipped ({error.stderr.strip()})")
            return 0
        git(
            checkout,
            "sparse-checkout",
            "set",
            ".agents/skills",
            timeout=max(0.001, deadline - time.monotonic()),
        )
        try:
            git(checkout, "checkout", timeout=max(0.001, deadline - time.monotonic()))
        except subprocess.CalledProcessError as error:
            if not is_transport_failure(error):
                raise
            print(f"drift: skipped ({error.stderr.strip()})")
            return 0
        commit = git(checkout, "rev-parse", "HEAD")
        names = upstream_skills(checkout)
        findings = 0
        for name, expected in manifest["vendored"].items():
            if name not in names:
                print(f"{name}: removed upstream")
                findings += 1
                continue
            actual = file_hashes(checkout / ".agents/skills" / name)
            changed = sorted(
                path
                for path in expected.keys() | actual.keys()
                if expected.get(path) != actual.get(path)
            )
            print(
                f"{name}: changed ({', '.join(changed)})"
                if changed
                else f"{name}: unchanged"
            )
            findings += bool(changed)
        for name in manifest["excluded"]:
            if (
                name not in names
                or tree_hash(checkout, commit, name) != manifest["excluded_trees"][name]
            ):
                print(
                    f"info: excluded {name}: {'removed' if name not in names else 'changed'}"
                )
        for name in sorted(
            names - manifest["vendored"].keys() - manifest["excluded"].keys()
        ):
            print(f"{name}: unclassified")
            findings += 1
        print(f"drift: {findings} findings vs {branch}@{commit}")
    return 0


def provenance(manifest: Manifest, license_text: str) -> str:
    vendored = "\n".join(f"- `{name}`" for name in manifest["vendored"])
    excluded = "\n".join(
        f"- `{name}`: {reason}" for name, reason in manifest["excluded"].items()
    )
    return f"""# Upstream review skills

Source: {manifest["repo"]}, branch `{manifest["branch"]}`.
Commit: `{manifest["commit"]}`
Commit date: `{manifest["commit_date"]}`
Date vendored: `{manifest["vendored_date"]}`

The {len(manifest["vendored"])} vendored directories are byte-identical upstream copies:

{vendored}

The {len(manifest["excluded"])} excluded skills remain classified and watched by their Git tree hashes:

{excluded}

`.claude/skills` points to `../.agents/skills`; local `espcars-*` adaptations
live beside the upstream copies. Never edit vendored files directly.

To bump: use a clean upstream checkout and review new skills. In `.agents/upstream.json`,
add the name to `vendored` as `{{}}` or to `excluded` with a reason, then update
with `python script/vendor_skills.py update --from <checkout>`,
then `python script/vendor_skills.py verify`, then review the entire bump
(including the license, exclusions, reference mappings and skill frontmatter).
`verify` blocks offline; `drift` is report-only and has a total 15-second network
deadline. Set `ESPCARS_SKILLS_OFFLINE=1` to skip remote drift in an offline sandbox.

Under the ESPHome License, non-C++ ESPHome files, including these Markdown
skills, are MIT licensed. The MIT notice below is verbatim from upstream `LICENSE`.

## MIT License

{license_text.rstrip()}
"""


def update(root: Path, manifest: Manifest, checkout: Path) -> int:
    if root.resolve() == checkout.resolve():
        raise SkillsError("update: source checkout must differ from destination")
    if git(checkout, "status", "--porcelain", "--untracked-files=all"):
        raise SkillsError("update: source checkout is dirty")
    names = upstream_skills(checkout)
    unknown = names - manifest["vendored"].keys() - manifest["excluded"].keys()
    if unknown:
        raise SkillsError(
            f"update: unclassified upstream skills: {', '.join(sorted(unknown))}"
        )
    missing = manifest["vendored"].keys() - names
    if missing:
        raise SkillsError(
            f"update: missing vendored skills: {', '.join(sorted(missing))}"
        )
    commit = git(checkout, "rev-parse", "HEAD")
    commit_date = git(checkout, "show", "-s", "--format=%cI", "HEAD")
    hashes = {
        name: file_hashes(checkout / ".agents/skills" / name)
        for name in manifest["vendored"]
    }
    excluded_trees = {
        name: tree_hash(checkout, commit, name) for name in manifest["excluded"]
    }
    license_source = (checkout / "LICENSE").read_text(encoding="utf-8")
    license_text = license_source.split("## MIT License\n\n", 1)[1].split(
        "\n## GPLv3 License", 1
    )[0]
    if commit != manifest["commit"]:
        manifest["vendored_date"] = datetime.now(UTC).date().isoformat()
    manifest.update(
        commit=commit,
        commit_date=commit_date,
        vendored=hashes,
        excluded_trees=excluded_trees,
    )
    # Validate all inputs before replacing any local directory.
    for name in manifest["vendored"]:
        target = root / ".agents/skills" / name
        if target.is_symlink():
            raise SkillsError(f"update: unexpected symlink {target}")
    for name in manifest["vendored"]:
        target = root / ".agents/skills" / name
        if target.exists():
            shutil.rmtree(target)
        shutil.copytree(checkout / ".agents/skills" / name, target)
    (root / ".agents/upstream.json").write_text(
        json.dumps(manifest, indent=2) + "\n", encoding="utf-8"
    )
    (root / ".agents/UPSTREAM.md").write_text(
        provenance(manifest, license_text), encoding="utf-8"
    )
    print(f"update: pinned {commit}")
    return 0


def main(argv: list[str] | None = None, *, root: Path = ROOT) -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    sub = parser.add_subparsers(dest="command", required=True)
    sub.add_parser("verify")
    drift_parser = sub.add_parser("drift")
    drift_parser.add_argument("--upstream")
    drift_parser.add_argument("--branch")
    update_parser = sub.add_parser("update")
    update_parser.add_argument("--from", dest="checkout", required=True, type=Path)
    args = parser.parse_args(argv)
    try:
        manifest = load_manifest(root, allow_incomplete=args.command == "update")
        if args.command == "verify":
            return int(verify(root, manifest))
        if args.command == "update":
            return update(root, manifest, args.checkout.resolve())
        try:
            return drift(
                manifest,
                args.upstream or manifest["repo"],
                args.branch or manifest["branch"],
            )
        except subprocess.TimeoutExpired:
            print(f"drift: skipped (network timeout after at most {NETWORK_TIMEOUT} s)")
            return 0
    except (
        OSError,
        ValueError,
        SkillsError,
        subprocess.CalledProcessError,
        IndexError,
    ) as error:
        print(f"{args.command}: error: {error}", file=sys.stderr)
        if isinstance(error, subprocess.CalledProcessError) and error.stderr:
            print(error.stderr.strip(), file=sys.stderr)
        return 1


if __name__ == "__main__":
    sys.exit(main())
