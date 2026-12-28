#!/usr/bin/env python3
from __future__ import annotations

import hashlib
import json
import os
import platform
import re
import shutil
import stat
import subprocess
import sys
import tempfile
import time
import urllib.parse
import urllib.error
import urllib.request
import zipfile
from dataclasses import dataclass
from pathlib import Path
from typing import Any


LOCKFILE_NAME = "project_manifest.lock.json"
GITHUB_API_ACCEPT = "application/vnd.github+json"
GITHUB_API_VERSION = "2022-11-28"
RELEASE_NOTES_MAX_CHARS = 8000
PRERELEASE_TAG_RE = re.compile(r"(?:alpha|beta|preview|pre|rc)", re.IGNORECASE)


@dataclass(frozen=True)
class GitHubRepo:
    owner: str
    name: str

    @property
    def slug(self) -> str:
        return f"{self.owner}/{self.name}"


@dataclass(frozen=True)
class GitHubReleaseSource:
    repo: GitHubRepo
    tag_template: str


@dataclass(frozen=True)
class GitHubRelease:
    repo: GitHubRepo
    tag_name: str
    name: str
    html_url: str
    body: str
    published_at: str
    prerelease: bool


@dataclass(frozen=True)
class GitRemoteTag:
    name: str
    commit: str


class FetchError(RuntimeError):
    pass


def configure_text_output() -> None:
    for stream in (sys.stdout, sys.stderr):
        if hasattr(stream, "reconfigure"):
            stream.reconfigure(errors="replace")


def get_repo_root() -> Path:
    return Path(__file__).resolve().parents[1]


def load_manifest(path: Path) -> dict[str, Any]:
    if not path.exists():
        raise FetchError(f"manifest not found: {path}")
    try:
        return json.loads(path.read_text(encoding="utf-8"))
    except json.JSONDecodeError as exc:
        raise FetchError(f"failed to parse manifest {path}: {exc}") from exc


def split_names(values: list[str] | None) -> set[str]:
    names: set[str] = set()
    for value in values or []:
        for part in value.split(","):
            part = part.strip()
            if part:
                names.add(part)
    return names


def note(message: str) -> None:
    print(f"[fetch] {message}")


def warn(message: str) -> None:
    print(f"[fetch] warning: {message}", file=sys.stderr)


def utc_now() -> str:
    return time.strftime("%Y-%m-%dT%H:%M:%SZ", time.gmtime())


def run(args: list[str], cwd: Path | None = None, capture: bool = True) -> str:
    result = subprocess.run(
        args,
        cwd=str(cwd) if cwd else None,
        stdout=subprocess.PIPE if capture else None,
        stderr=subprocess.PIPE if capture else None,
    )
    stdout = result.stdout.decode("utf-8", errors="replace") if isinstance(result.stdout, bytes) else result.stdout
    stderr = result.stderr.decode("utf-8", errors="replace") if isinstance(result.stderr, bytes) else result.stderr
    if result.returncode != 0:
        command = " ".join(args)
        details = ""
        if capture:
            stdout_text = stdout.strip() if stdout else ""
            stderr_text = stderr.strip() if stderr else ""
            if stdout_text:
                details += f"\nstdout:\n{stdout_text}"
            if stderr_text:
                details += f"\nstderr:\n{stderr_text}"
        raise FetchError(f"command failed ({result.returncode}): {command}{details}")
    return stdout.strip() if capture and stdout else ""


def run_ok(args: list[str], cwd: Path | None = None) -> bool:
    result = subprocess.run(
        args,
        cwd=str(cwd) if cwd else None,
        text=True,
        stdout=subprocess.DEVNULL,
        stderr=subprocess.DEVNULL,
    )
    return result.returncode == 0


def git(cwd: Path, *args: str, capture: bool = True) -> str:
    return run(["git", *args], cwd=cwd, capture=capture)


def git_ok(cwd: Path, *args: str) -> bool:
    return run_ok(["git", *args], cwd=cwd)


def require_git() -> None:
    if shutil.which("git") is None:
        raise FetchError("git executable was not found in PATH")


def hash_file(path: Path) -> str:
    digest = hashlib.sha256()
    with path.open("rb") as file:
        for chunk in iter(lambda: file.read(1024 * 1024), b""):
            digest.update(chunk)
    return digest.hexdigest()


def write_json_if_changed(path: Path, value: dict[str, Any]) -> None:
    content = json.dumps(value, indent=2, sort_keys=True) + "\n"
    if path.exists() and path.read_text(encoding="utf-8") == content:
        return
    path.parent.mkdir(parents=True, exist_ok=True)
    path.write_text(content, encoding="utf-8", newline="\n")


def write_manifest_if_changed(path: Path, value: dict[str, Any]) -> None:
    content = json.dumps(value, indent=4) + "\n"
    if path.exists() and path.read_text(encoding="utf-8") == content:
        return
    path.parent.mkdir(parents=True, exist_ok=True)
    path.write_text(content, encoding="utf-8", newline="\n")


def read_json(path: Path) -> dict[str, Any] | None:
    if not path.exists():
        return None
    try:
        value = json.loads(path.read_text(encoding="utf-8"))
    except json.JSONDecodeError:
        return None
    return value if isinstance(value, dict) else None


def read_lockfile(path: Path) -> dict[str, Any] | None:
    lockfile = read_json(path)
    if lockfile is None:
        return None
    entries = lockfile.get("third_parties")
    if not isinstance(entries, list):
        raise FetchError(f"invalid lockfile, missing third_parties array: {path}")
    return lockfile


def lock_entries_by_name(lockfile: dict[str, Any] | None) -> dict[str, dict[str, Any]]:
    if lockfile is None:
        return {}
    entries: dict[str, dict[str, Any]] = {}
    for entry in lockfile.get("third_parties", []):
        if not isinstance(entry, dict):
            continue
        name = str(entry.get("name", "")).strip()
        if name:
            entries[name] = entry
    return entries


def github_repo_from_url(url: str) -> GitHubRepo | None:
    raw = url.strip()
    if raw.startswith("git@github.com:"):
        path = raw[len("git@github.com:") :]
    else:
        parsed = urllib.parse.urlparse(raw)
        if parsed.scheme == "ssh" and parsed.hostname == "github.com":
            path = parsed.path.lstrip("/")
        elif parsed.hostname == "github.com":
            path = parsed.path.lstrip("/")
        else:
            return None

    parts = path.strip("/").split("/")
    if len(parts) < 2:
        return None
    owner = parts[0].strip()
    name = parts[1].strip()
    if name.lower().endswith(".git"):
        name = name[:-4]
    if not owner or not name:
        return None
    return GitHubRepo(owner=owner, name=name)


def github_release_source_from_url_template(url_template: str) -> GitHubReleaseSource | None:
    parsed = urllib.parse.urlparse(url_template.strip())
    if parsed.hostname != "github.com":
        return None
    parts = parsed.path.strip("/").split("/")
    if len(parts) < 5 or parts[2] != "releases" or parts[3] != "download":
        return None
    repo = GitHubRepo(owner=parts[0], name=parts[1])
    return GitHubReleaseSource(repo=repo, tag_template=urllib.parse.unquote(parts[4]))


def release_tag_from_version(tag_template: str, version: str) -> str:
    return tag_template.replace("{Version}", version)


def version_from_release_tag(tag_template: str, tag: str) -> str | None:
    if "{Version}" not in tag_template:
        return tag
    prefix, suffix = tag_template.split("{Version}", 1)
    if not tag.startswith(prefix) or (suffix and not tag.endswith(suffix)):
        return None
    end = len(tag) - len(suffix) if suffix else len(tag)
    return tag[len(prefix) : end]


def normalize_release_tag_request(tag_template: str, requested: str) -> tuple[str, str | None]:
    tag = requested.strip()
    if not tag:
        raise FetchError("empty release tag")
    version = version_from_release_tag(tag_template, tag)
    if version is not None:
        return tag, version
    if "{Version}" in tag_template:
        return release_tag_from_version(tag_template, tag), tag
    return tag, tag


def github_release_from_response(repo: GitHubRepo, value: dict[str, Any]) -> GitHubRelease:
    tag = str(value.get("tag_name", "")).strip()
    if not tag:
        raise FetchError(f"{repo.slug}: GitHub release response did not include tag_name")
    return GitHubRelease(
        repo=repo,
        tag_name=tag,
        name=str(value.get("name") or tag),
        html_url=str(value.get("html_url") or ""),
        body=str(value.get("body") or ""),
        published_at=str(value.get("published_at") or ""),
        prerelease=bool(value.get("prerelease")),
    )


def github_api_json(path: str) -> dict[str, Any]:
    api_path = path if path.startswith("/") else f"/{path}"
    gh_error = ""
    if shutil.which("gh") is not None:
        try:
            output = run(
                [
                    "gh",
                    "api",
                    "-H",
                    f"Accept: {GITHUB_API_ACCEPT}",
                    "-H",
                    f"X-GitHub-Api-Version: {GITHUB_API_VERSION}",
                    api_path,
                ]
            )
            value = json.loads(output)
            if isinstance(value, dict):
                return value
            raise FetchError(f"GitHub API response is not an object: {api_path}")
        except (FetchError, json.JSONDecodeError) as exc:
            gh_error = f"\n  gh api failed first: {exc}"

    url = f"https://api.github.com{api_path}"
    request = urllib.request.Request(
        url,
        headers={
            "Accept": GITHUB_API_ACCEPT,
            "X-GitHub-Api-Version": GITHUB_API_VERSION,
            "User-Agent": "radray-fetch",
        },
    )
    token = os.environ.get("GH_TOKEN") or os.environ.get("GITHUB_TOKEN")
    if token:
        request.add_header("Authorization", f"Bearer {token}")

    try:
        with urllib.request.urlopen(request) as response:
            value = json.loads(response.read().decode("utf-8"))
    except urllib.error.HTTPError as exc:
        detail = exc.read().decode("utf-8", errors="replace").strip()
        raise FetchError(f"GitHub API request failed: {url}\n  HTTP {exc.code}: {detail}{gh_error}") from exc
    except urllib.error.URLError as exc:
        raise FetchError(f"GitHub API request failed: {url}\n  {exc}{gh_error}") from exc
    except json.JSONDecodeError as exc:
        raise FetchError(f"GitHub API response was not valid JSON: {url}{gh_error}") from exc

    if not isinstance(value, dict):
        raise FetchError(f"GitHub API response is not an object: {url}{gh_error}")
    return value


def github_latest_release(repo: GitHubRepo) -> GitHubRelease:
    return github_release_from_response(repo, github_api_json(f"/repos/{repo.slug}/releases/latest"))


def github_release_by_tag(repo: GitHubRepo, tag: str) -> GitHubRelease:
    encoded_tag = urllib.parse.quote(tag, safe="")
    return github_release_from_response(repo, github_api_json(f"/repos/{repo.slug}/releases/tags/{encoded_tag}"))


def is_github_release_not_found(exc: FetchError) -> bool:
    return "api.github.com/repos/" in str(exc) and "HTTP 404" in str(exc)


def print_release_note(release: GitHubRelease) -> None:
    title = release.name if release.name != release.tag_name else release.tag_name
    print(f"  release: {title} ({release.tag_name})")
    if release.published_at:
        print(f"  published: {release.published_at}")
    if release.html_url:
        print(f"  url: {release.html_url}")

    body = release.body.strip()
    if not body:
        print("  release note: <empty>")
        return
    if len(body) > RELEASE_NOTES_MAX_CHARS:
        body = body[:RELEASE_NOTES_MAX_CHARS].rstrip() + "\n  ... <truncated>"
    print("  release note:")
    for line in body.splitlines():
        print(f"    {line}")


def print_default_ref_note(repo_url: str, remote_commit: str) -> None:
    repo = github_repo_from_url(repo_url)
    print(f"  remote HEAD: {remote_commit}")
    if repo is not None:
        print(f"  commits: https://github.com/{repo.slug}/commits/{remote_commit}")


def print_branch_ref_note(repo_url: str, branch: str, remote_commit: str) -> None:
    parsed = urllib.parse.urlparse(repo_url)
    print(f"  remote branch: {branch}")
    print(f"  commit: {remote_commit}")
    repo = github_repo_from_url(repo_url)
    if repo is not None:
        print(f"  commits: https://github.com/{repo.slug}/commits/{branch}")
    elif parsed.hostname == "gitlab.com":
        path = parsed.path.strip("/")
        if path.lower().endswith(".git"):
            path = path[:-4]
        print(f"  commits: https://gitlab.com/{path}/-/commits/{branch}")


def print_git_tag_note(repo_url: str, tag: GitRemoteTag) -> None:
    repo = github_repo_from_url(repo_url)
    print(f"  git tag: {tag.name}")
    print(f"  commit: {tag.commit}")
    if repo is not None:
        print(f"  tag url: https://github.com/{repo.slug}/releases/tag/{tag.name}")


def is_local_url(url: str) -> bool:
    """True when the artifact URL points at a local file rather than a remote download."""
    return url.startswith("file://") or "://" not in url


def local_path_from_url(repo_root: Path, url: str) -> Path:
    if url.startswith("file://"):
        url = url[len("file://") :]
    path = Path(url)
    if not path.is_absolute():
        path = repo_root / path
    return path


def hash_url(url: str, repo_root: Path | None = None) -> str:
    if is_local_url(url):
        path = local_path_from_url(repo_root or Path.cwd(), url)
        if not path.is_file():
            raise FetchError(f"local SDK archive not found: {path}")
        return hash_file(path)
    digest = hashlib.sha256()
    request = urllib.request.Request(url, headers={"User-Agent": "radray-fetch"})
    try:
        with urllib.request.urlopen(request) as response:
            for chunk in iter(lambda: response.read(1024 * 1024), b""):
                digest.update(chunk)
    except urllib.error.HTTPError as exc:
        detail = exc.read().decode("utf-8", errors="replace").strip()
        raise FetchError(f"failed to hash remote file: {url}\n  HTTP {exc.code}: {detail}") from exc
    except urllib.error.URLError as exc:
        raise FetchError(f"failed to hash remote file: {url}\n  {exc}") from exc
    return digest.hexdigest()


def safe_rmtree(path: Path, allowed_root: Path) -> None:
    resolved = path.resolve()
    root = allowed_root.resolve()
    if resolved == root or not resolved.is_relative_to(root):
        raise FetchError(f"refusing to remove path outside managed root: {resolved}")

    def remove_readonly(function: Any, child: str, _exc_info: Any) -> None:
        os.chmod(child, stat.S_IWRITE)
        function(child)

    try:
        shutil.rmtree(resolved, onexc=remove_readonly)
    except TypeError:
        shutil.rmtree(resolved, onerror=remove_readonly)


def normalize_git_url(url: str) -> str:
    normalized = url.strip().replace("\\", "/").rstrip("/")
    if normalized.lower().endswith(".git"):
        normalized = normalized[:-4]
    return normalized.lower()


def ref_from_source(source: dict[str, Any]) -> tuple[str, str]:
    for key, kind in (("Commit", "commit"), ("Tag", "tag"), ("Branch", "branch")):
        value = source.get(key)
        if value is not None and str(value).strip():
            return kind, str(value).strip()
    return "default", ""


def ref_label(source: dict[str, Any]) -> str:
    kind, value = ref_from_source(source)
    return "default" if kind == "default" else f"{kind} {value}"


def tag_suffix_pattern(tag: str) -> str | None:
    match = re.match(r"^v?\d+(?:[._-]\d+)*(?:[A-Za-z]\d*)?(-[A-Za-z].+)$", tag)
    if not match:
        return None
    return f"*{match.group(1)}"


def short_commit(commit: str) -> str:
    return commit[:12]


def is_full_sha(value: str) -> bool:
    return len(value) == 40 and all(char in "0123456789abcdefABCDEF" for char in value)


def manifest_git_sources(manifest: dict[str, Any], only: set[str] | None = None) -> list[dict[str, Any]]:
    parties = manifest.get("ThirdParties") or []
    if not isinstance(parties, list):
        raise FetchError("manifest field ThirdParties must be an array")

    sources: list[dict[str, Any]] = []
    seen: set[str] = set()
    for source in parties:
        if not isinstance(source, dict):
            raise FetchError("ThirdParties entries must be objects")
        name = str(source.get("Name", "")).strip()
        if not name:
            raise FetchError("ThirdParties entry is missing Name")
        if name in seen:
            raise FetchError(f"duplicate third party name: {name}")
        seen.add(name)
        if only and name not in only:
            continue

        source_type = str(source.get("Type", "")).strip()
        if source_type != "git":
            warn(f"{name}: unsupported third party type: {source_type}")
            continue
        sources.append(source)
    return sources


def sdk_artifacts(manifest: dict[str, Any], only: set[str] | None = None) -> list[dict[str, Any]]:
    artifacts = manifest.get("Artifacts") or []
    if not isinstance(artifacts, list):
        raise FetchError("manifest field Artifacts must be an array")

    result: list[dict[str, Any]] = []
    seen: set[str] = set()
    for artifact in artifacts:
        if not isinstance(artifact, dict):
            raise FetchError("Artifacts entries must be objects")
        name = str(artifact.get("Name", "")).strip()
        if not name:
            raise FetchError("Artifacts entry is missing Name")
        if name in seen:
            raise FetchError(f"duplicate SDK artifact name: {name}")
        seen.add(name)
        if only and name not in only:
            continue
        result.append(artifact)
    return result


class GitDependencyFetcher:
    def __init__(
        self,
        repo_root: Path,
        target_root: Path,
        only: set[str] | None = None,
        update: bool = False,
        force: bool = False,
        lockfile: Path | None = None,
        use_lock: bool = True,
    ) -> None:
        self.repo_root = repo_root.resolve()
        self.target_root = target_root.resolve()
        self.only = only or set()
        self.update = update
        self.force = force
        self.lockfile = (lockfile or self.repo_root / LOCKFILE_NAME).resolve()
        self.use_lock = use_lock
        self.lock_data = read_lockfile(self.lockfile) if self.use_lock and self.lockfile.exists() else None
        self.lock_entries = lock_entries_by_name(self.lock_data)

    def fetch_manifest(self, manifest: dict[str, Any]) -> None:
        require_git()
        for source in manifest_git_sources(manifest, self.only):
            install_source = self.source_for_install(source)
            updated_entry = None
            if self.update and self.is_mutable_ref(source) and self.lock_data:
                note(f"{source['Name']}: refreshing locked {ref_label(source)}")
                updated_entry = self.lock_entry_for_source(source)
                install_source["Commit"] = updated_entry["commit"]

            self.fetch_one(install_source)
            if updated_entry is not None and updated_entry != self.lock_entries[str(source["Name"])]:
                self.lock_entries[str(source["Name"])] = updated_entry
                self.lock_data["third_parties"] = list(self.lock_entries.values())
                self.lock_data["generated_at_utc"] = utc_now()
                self.write_updated_lockfile(self.lock_data)

    def lock_manifest(self, manifest: dict[str, Any]) -> None:
        require_git()
        sources = manifest_git_sources(manifest)
        selected_names = self.only or {str(source["Name"]) for source in sources}
        old_entries = lock_entries_by_name(read_lockfile(self.lockfile) if self.lockfile.exists() else None)

        entries: list[dict[str, Any]] = []
        for source in sources:
            name = str(source["Name"])
            if name in selected_names or name not in old_entries:
                note(f"{name}: locking {ref_label(source)}")
                entries.append(self.lock_entry_for_source(source))
            else:
                entries.append(old_entries[name])

        write_json_if_changed(
            self.lockfile,
            {
                "schema_version": 1,
                "manager": "radray-fetch",
                "generated_at_utc": utc_now(),
                "third_parties": entries,
            },
        )
        note(f"lockfile written: {self.lockfile}")

    def status_manifest(self, manifest: dict[str, Any]) -> int:
        problem_count = 0
        sources = manifest_git_sources(manifest, self.only)
        if not sources:
            note("no git third-party dependencies matched")
            return 0

        for source in sources:
            status, detail, problem = self.status_one(source)
            if problem:
                problem_count += 1
            print(f"{str(source['Name']):24} {status:14} {detail}")
        return problem_count

    def prune_manifest(self, manifest: dict[str, Any]) -> None:
        manifest_names = {str(source["Name"]) for source in manifest_git_sources(manifest)}
        if not self.target_root.exists():
            note(f"third-party directory does not exist: {self.target_root}")
            return

        for child in sorted(self.target_root.iterdir(), key=lambda path: path.name.lower()):
            if child.name == ".radray-state":
                continue
            if child.name in manifest_names:
                continue
            if self.only and child.name not in self.only:
                continue
            self.prune_path(child)

        state_dir = self.target_root / ".radray-state"
        if state_dir.exists():
            for state_file in sorted(state_dir.glob("*.json")):
                if state_file.stem not in manifest_names:
                    state_file.unlink()
                    note(f"pruned stale state: {state_file.name}")

    def refetch_manifest(self, manifest: dict[str, Any]) -> None:
        require_git()
        for source in manifest_git_sources(manifest, self.only):
            name = str(source["Name"])
            target = self.target_root / name
            if target.exists():
                note(f"{name}: removing existing checkout")
                safe_rmtree(target, self.target_root)
            self.fetch_one(self.source_for_install(source))

    def check_release_updates_manifest(self, manifest: dict[str, Any]) -> int:
        update_count = 0
        sources = manifest_git_sources(manifest, self.only)
        if not sources:
            note("no git third-party dependencies matched")
            return 0

        for source in sources:
            name = str(source["Name"])
            kind, value = ref_from_source(source)

            if kind in {"default", "branch"}:
                try:
                    remote_commit = self.resolve_source_commit(source)
                except FetchError as exc:
                    print(f"{name}: failed to query remote {ref_label(source)}: {exc}", file=sys.stderr)
                    continue
                current_commit = self.current_commit_for_update_check(source)
                if current_commit and current_commit.lower() == remote_commit.lower():
                    print(f"{name}: up to date ({ref_label(source)} at {short_commit(remote_commit)})")
                    continue
                update_count += 1
                current_label = short_commit(current_commit) if current_commit else "not installed/locked"
                print(f"{name}: update available ({ref_label(source)} {current_label} -> {short_commit(remote_commit)})")
                if kind == "branch":
                    print_branch_ref_note(str(source.get("Git", "")), value, remote_commit)
                else:
                    print_default_ref_note(str(source.get("Git", "")), remote_commit)
                continue

            if kind != "tag":
                print(f"{name}: skipped, {ref_label(source)} is not managed by GitHub release update")
                continue

            repo = github_repo_from_url(str(source.get("Git", "")))
            if repo is None:
                print(f"{name}: skipped, Git remote is not a GitHub repository")
                continue

            tag_pattern = tag_suffix_pattern(value)
            if tag_pattern:
                release = None
                try:
                    remote_tag = self.latest_remote_stable_tag(str(source.get("Git", "")), name, tag_pattern)
                except FetchError as exc:
                    print(f"{name}: failed to query latest remote tag: {exc}", file=sys.stderr)
                    continue
                latest_tag = remote_tag.name
                latest_label = f"{remote_tag.name} ({short_commit(remote_tag.commit)})"
            else:
                release = self.try_github_latest_release(repo)
                if release is not None:
                    latest_tag = release.tag_name
                    latest_label = release.tag_name
                else:
                    try:
                        remote_tag = self.latest_remote_stable_tag(str(source.get("Git", "")), name)
                    except FetchError as exc:
                        print(f"{name}: failed to query latest remote tag: {exc}", file=sys.stderr)
                        continue
                    latest_tag = remote_tag.name
                    latest_label = f"{remote_tag.name} ({short_commit(remote_tag.commit)})"

            if value == latest_tag:
                print(f"{name}: up to date ({value})")
                continue

            update_count += 1
            print(f"{name}: update available ({value} -> {latest_label})")
            if release is not None:
                print_release_note(release)
            else:
                print_git_tag_note(str(source.get("Git", "")), remote_tag)
        return update_count

    def update_release_manifest(
        self,
        manifest_path: Path,
        manifest: dict[str, Any],
        requested_tag: str | None = None,
    ) -> None:
        require_git()
        sources = manifest_git_sources(manifest, self.only)
        if not sources:
            note("no git third-party dependencies matched")
            return
        if requested_tag and len(sources) != 1:
            raise FetchError("updating to a specific tag requires exactly one dependency selected with --only")

        manifest_changed = False
        lock_names: set[str] = set()
        install_names: set[str] = set()
        for source in sources:
            name = str(source["Name"])
            kind, value = ref_from_source(source)
            if kind in {"default", "branch"}:
                if requested_tag:
                    raise FetchError(f"{name}: cannot update {ref_label(source)} to a release tag")
                remote_commit = self.resolve_source_commit(source)
                current_commit = self.current_commit_for_update_check(source)
                if current_commit and current_commit.lower() == remote_commit.lower():
                    note(f"{name}: already locked/installed at {ref_label(source)} {short_commit(remote_commit)}")
                else:
                    current_label = short_commit(current_commit) if current_commit else "not installed/locked"
                    note(f"{name}: updating {ref_label(source)} {current_label} -> {short_commit(remote_commit)}")
                    if kind == "branch":
                        print_branch_ref_note(str(source.get("Git", "")), value, remote_commit)
                    else:
                        print_default_ref_note(str(source.get("Git", "")), remote_commit)
                lock_names.add(name)
                install_names.add(name)
                continue

            if kind != "tag":
                if requested_tag:
                    raise FetchError(f"{name}: cannot update {ref_label(source)} to a release tag")
                warn(f"{name}: skipped, {ref_label(source)} is not managed by GitHub release update")
                continue

            repo = github_repo_from_url(str(source.get("Git", "")))
            if repo is None:
                warn(f"{name}: skipped, Git remote is not a GitHub repository")
                continue

            release: GitHubRelease | None
            remote_tag: GitRemoteTag | None = None
            tag_pattern = None if requested_tag else tag_suffix_pattern(value)
            if requested_tag:
                release = self.try_github_release_by_tag(repo, requested_tag)
                if release is None:
                    remote_tag = self.remote_tag(str(source.get("Git", "")), requested_tag, name)
                    latest_tag = remote_tag.name
                else:
                    latest_tag = release.tag_name
            elif tag_pattern:
                release = None
                remote_tag = self.latest_remote_stable_tag(str(source.get("Git", "")), name, tag_pattern)
                latest_tag = remote_tag.name
            else:
                release = self.try_github_latest_release(repo)
                if release is None:
                    remote_tag = self.latest_remote_stable_tag(str(source.get("Git", "")), name)
                    latest_tag = remote_tag.name
                else:
                    latest_tag = release.tag_name

            old_ref = ref_label(source)
            if source.get("Tag") == latest_tag and "Branch" not in source and "Commit" not in source:
                note(f"{name}: already uses {latest_tag}")
            else:
                source["Tag"] = latest_tag
                manifest_changed = True
                note(f"{name}: manifest updated {old_ref} -> tag {latest_tag}")
                if release is not None:
                    print_release_note(release)
                elif remote_tag is not None:
                    print_git_tag_note(str(source.get("Git", "")), remote_tag)

            lock_names.add(name)
            install_names.add(name)

        if not install_names:
            note("nothing to update")
            return

        lock_data = self.lock_data_for_update(manifest, lock_names)
        if manifest_changed:
            write_manifest_if_changed(manifest_path, manifest)
        else:
            note("manifest already up to date")
        self.write_updated_lockfile(lock_data)
        self.reload_lockfile()
        self.install_updated_sources(manifest, install_names)

    def lock_data_for_update(self, manifest: dict[str, Any], changed_names: set[str]) -> dict[str, Any] | None:
        if not self.use_lock:
            return None

        sources = manifest_git_sources(manifest)
        old_entries = lock_entries_by_name(read_lockfile(self.lockfile) if self.lockfile.exists() else None)
        entries: list[dict[str, Any]] = []
        for source in sources:
            name = str(source["Name"])
            if name in changed_names:
                note(f"{name}: updating lockfile entry")
                entries.append(self.lock_entry_for_source(source))
            elif name in old_entries:
                entries.append(old_entries[name])
            else:
                note(f"{name}: adding missing lockfile entry")
                entries.append(self.lock_entry_for_source(source))

        return {
            "schema_version": 1,
            "manager": "radray-fetch",
            "generated_at_utc": utc_now(),
            "third_parties": entries,
        }

    def write_updated_lockfile(self, lock_data: dict[str, Any] | None) -> None:
        if lock_data is None:
            return
        write_json_if_changed(self.lockfile, lock_data)
        note(f"lockfile written: {self.lockfile}")

    def reload_lockfile(self) -> None:
        self.lock_data = read_lockfile(self.lockfile) if self.use_lock and self.lockfile.exists() else None
        self.lock_entries = lock_entries_by_name(self.lock_data)

    def install_updated_sources(self, manifest: dict[str, Any], names: set[str]) -> None:
        for source in manifest_git_sources(manifest, names):
            self.fetch_one(self.source_for_install(source))

    def current_commit_for_update_check(self, source: dict[str, Any]) -> str | None:
        name = str(source["Name"])
        if self.use_lock:
            entry = self.lock_entries.get(name)
            commit = str(entry.get("commit", "")).strip() if entry else ""
            if commit:
                return commit

        target = self.target_root / name
        if not target.exists() or not git_ok(target, "rev-parse", "--is-inside-work-tree"):
            return None
        try:
            self.validate_existing_repo(target, str(source.get("Git", "")), name)
            return self.current_head(target)
        except FetchError:
            return None

    def fetch_one(self, source: dict[str, Any]) -> None:
        name = str(source["Name"])
        repo_url = str(source.get("Git", "")).strip()
        if not repo_url:
            raise FetchError(f"{name}: missing Git URL")

        self.target_root.mkdir(parents=True, exist_ok=True)
        target = self.target_root / name
        note(f"{name}: resolving {ref_label(source)}")

        if target.exists():
            self.validate_existing_repo(target, repo_url, name)
            satisfied = self.is_satisfied(target, source)
            if satisfied and (not self.update or not self.is_mutable_ref(source)):
                self.write_state(target, source)
                note(f"{name}: already installed at requested version")
                return
            self.ensure_can_change(target, name)
            self.checkout_ref(target, source, existing=True)
        else:
            note(f"{name}: cloning {repo_url}")
            run(["git", "clone", repo_url, str(target)], capture=False)
            self.checkout_ref(target, source, existing=False)

        self.apply_patch_if_needed(target, source)
        self.write_state(target, source)
        note(f"{name}: installed {ref_label(source)}")

    def source_for_install(self, source: dict[str, Any]) -> dict[str, Any]:
        if not self.use_lock or not self.lock_data:
            return source
        name = str(source["Name"])
        entry = self.lock_entries.get(name)
        if entry is None:
            raise FetchError(f"{name}: missing from lockfile, run the lock command or use --no-lock")

        manifest_git = normalize_git_url(str(source.get("Git", "")))
        locked_git = normalize_git_url(str(entry.get("git", "")))
        if manifest_git != locked_git:
            raise FetchError(
                f"{name}: lockfile remote does not match manifest\n"
                f"  manifest: {source.get('Git', '')}\n"
                f"  lockfile: {entry.get('git', '')}"
            )

        commit = str(entry.get("commit", "")).strip()
        if not commit:
            raise FetchError(f"{name}: lockfile entry is missing commit")

        locked_source = dict(source)
        locked_source.pop("Tag", None)
        locked_source.pop("Branch", None)
        locked_source["Commit"] = commit
        return locked_source

    def lock_entry_for_source(self, source: dict[str, Any]) -> dict[str, Any]:
        spec = self.desired_state_spec(source)
        spec["commit"] = self.resolve_source_commit(source)
        return spec

    def resolve_source_commit(self, source: dict[str, Any]) -> str:
        name = str(source["Name"])
        repo_url = str(source.get("Git", "")).strip()
        if not repo_url:
            raise FetchError(f"{name}: missing Git URL")

        kind, value = ref_from_source(source)
        if kind == "commit":
            if is_full_sha(value):
                return value.lower()
            target = self.target_root / name
            if target.exists() and git_ok(target, "rev-parse", "--is-inside-work-tree"):
                self.validate_existing_repo(target, repo_url, name)
                if not git_ok(target, "rev-parse", "--verify", f"{value}^{{commit}}"):
                    self.fetch_all(target)
                return git(target, "rev-parse", f"{value}^{{commit}}")
            raise FetchError(f"{name}: commit lock requires a full 40-character SHA or an installed repo")
        if kind == "tag":
            return self.resolve_remote_tag(repo_url, value, name)
        if kind == "branch":
            return self.resolve_remote_branch(repo_url, value, name)
        return self.resolve_remote_head(repo_url, name)

    def status_one(self, source: dict[str, Any]) -> tuple[str, str, bool]:
        name = str(source["Name"])
        target = self.target_root / name
        if not target.exists():
            return "missing", f"{ref_label(source)} is not installed", True
        if not git_ok(target, "rev-parse", "--is-inside-work-tree"):
            return "invalid", f"target is not a git repository: {target}", True

        try:
            self.validate_existing_repo(target, str(source.get("Git", "")), name)
        except FetchError as exc:
            return "remote-mismatch", str(exc).replace("\n", "; "), True

        install_source = self.source_for_install(source)
        current = self.current_head(target)
        kind, value = ref_from_source(install_source)
        detail = f"{ref_label(source)} at {short_commit(current)}"
        problem = False
        status = "ok"

        if kind == "commit":
            expected = value.lower()
            if not current.lower().startswith(expected) and not expected.startswith(current.lower()):
                status = "mismatch"
                detail += f", expected {short_commit(expected)}"
                problem = True
        elif kind == "tag":
            tag_commit = self.try_tag_commit(target, value)
            if tag_commit is None:
                status = "tag-missing"
                detail += f", local tag {value} is missing"
                problem = True
            elif tag_commit != current:
                status = "mismatch"
                detail += f", expected {short_commit(tag_commit)}"
                problem = True
        elif kind == "branch":
            branch = git(target, "branch", "--show-current")
            if branch != value:
                status = "mismatch"
                detail += f", expected branch {value}"
                problem = True

        state = read_json(self.state_path(target))
        desired = self.desired_state_spec(install_source)
        if not self.patch_is_satisfied(target, install_source, state, current, desired):
            status = "patch-missing"
            detail += ", patch is not applied"
            problem = True

        dirty = self.tracked_status(target)
        if dirty:
            detail += ", tracked files modified"
            if not problem:
                status = "dirty"
            problem = True
        return status, detail, problem

    def prune_path(self, path: Path) -> None:
        if not path.is_dir():
            if self.force:
                path.unlink()
                note(f"pruned file: {path.name}")
            else:
                warn(f"{path.name}: not a directory, use --force to remove")
            return

        if git_ok(path, "rev-parse", "--is-inside-work-tree"):
            status = self.tracked_status(path)
            if status and not self.force:
                raise FetchError(f"{path.name}: local tracked changes prevent pruning, rerun with --force")
        elif not self.force:
            raise FetchError(f"{path.name}: unmanaged directory, rerun prune with --force to remove it")

        safe_rmtree(path, self.target_root)
        note(f"pruned dependency: {path.name}")

    def validate_existing_repo(self, target: Path, repo_url: str, name: str) -> None:
        if not git_ok(target, "rev-parse", "--is-inside-work-tree"):
            raise FetchError(f"{name}: target exists but is not a git repository: {target}")
        current_url = git(target, "config", "--get", "remote.origin.url")
        if normalize_git_url(current_url) != normalize_git_url(repo_url):
            raise FetchError(
                f"{name}: remote URL mismatch\n"
                f"  manifest: {repo_url}\n"
                f"  existing: {current_url}"
            )

    def is_satisfied(self, target: Path, source: dict[str, Any]) -> bool:
        state = read_json(self.state_path(target))
        desired = self.desired_state_spec(source)
        head = self.current_head(target)
        if state and state.get("spec") == desired and state.get("commit") == head:
            return True

        kind, value = ref_from_source(source)
        if kind == "commit":
            expected = value.lower()
            same_ref = head.lower().startswith(expected) or expected.startswith(head.lower())
        elif kind == "tag":
            tag_commit = self.try_tag_commit(target, value)
            same_ref = tag_commit is not None and tag_commit == head
        elif kind == "branch":
            same_ref = git(target, "branch", "--show-current") == value
        else:
            same_ref = True

        if not same_ref:
            return False
        if not self.patch_is_satisfied(target, source, state, head, desired):
            return False

        status = self.tracked_status(target)
        if status and not source.get("Patch"):
            warn(f"{source['Name']}: requested version is present but tracked files are modified")
        return True

    def patch_is_satisfied(
        self,
        target: Path,
        source: dict[str, Any],
        state: dict[str, Any] | None,
        head: str,
        desired: dict[str, Any],
    ) -> bool:
        patch_value = source.get("Patch")
        if not patch_value:
            return True
        if state and state.get("spec") == desired and state.get("commit") == head:
            return True
        patch_path = self.repo_root / str(patch_value)
        if not patch_path.exists():
            raise FetchError(f"{source['Name']}: patch file not found: {patch_path}")
        return git_ok(target, "apply", "--reverse", "--check", str(patch_path))

    def ensure_can_change(self, target: Path, name: str) -> None:
        status = self.tracked_status(target)
        if not status:
            return
        if not self.force:
            raise FetchError(
                f"{name}: local tracked changes would be overwritten. "
                "Commit/remove them or rerun with --force."
            )
        git(target, "reset", "--hard", capture=False)

    def fetch_all(self, target: Path) -> None:
        git(target, "fetch", "--all", "--tags", "--prune", capture=False)

    def ls_remote(self, repo_url: str, *patterns: str) -> str:
        return run(["git", "ls-remote", repo_url, *patterns])

    def try_github_latest_release(self, repo: GitHubRepo) -> GitHubRelease | None:
        try:
            return github_latest_release(repo)
        except FetchError as exc:
            if not is_github_release_not_found(exc):
                warn(f"{repo.slug}: GitHub releases/latest unavailable, falling back to git tags: {exc}")
            return None

    def try_github_release_by_tag(self, repo: GitHubRepo, tag: str) -> GitHubRelease | None:
        try:
            return github_release_by_tag(repo, tag)
        except FetchError as exc:
            if not is_github_release_not_found(exc):
                warn(f"{repo.slug}: GitHub release for tag {tag} unavailable, falling back to git tag: {exc}")
            return None

    def latest_remote_stable_tag(self, repo_url: str, name: str, pattern: str = "refs/tags/v*") -> GitRemoteTag:
        output = run(["git", "ls-remote", "--tags", "--sort=-v:refname", repo_url, pattern])
        for line in output.splitlines():
            commit, ref = line.split("\t", 1)
            if not ref.startswith("refs/tags/"):
                continue
            tag = ref[len("refs/tags/") :]
            if tag.endswith("^{}"):
                tag = tag[:-3]
            if not tag or PRERELEASE_TAG_RE.search(tag):
                continue
            return GitRemoteTag(name=tag, commit=self.resolve_remote_tag(repo_url, tag, name))
        raise FetchError(f"{name}: no stable remote tags found")

    def remote_tag(self, repo_url: str, tag: str, name: str) -> GitRemoteTag:
        return GitRemoteTag(name=tag, commit=self.resolve_remote_tag(repo_url, tag, name))

    def resolve_remote_tag(self, repo_url: str, tag: str, name: str) -> str:
        output = self.ls_remote(repo_url, f"refs/tags/{tag}", f"refs/tags/{tag}^{{}}")
        direct: str | None = None
        peeled: str | None = None
        for line in output.splitlines():
            commit, ref = line.split("\t", 1)
            if ref == f"refs/tags/{tag}^{{}}":
                peeled = commit
            elif ref == f"refs/tags/{tag}":
                direct = commit
        commit = peeled or direct
        if commit is None:
            raise FetchError(f"{name}: remote tag not found: {tag}")
        return commit

    def resolve_remote_branch(self, repo_url: str, branch: str, name: str) -> str:
        output = self.ls_remote(repo_url, f"refs/heads/{branch}")
        for line in output.splitlines():
            commit, ref = line.split("\t", 1)
            if ref == f"refs/heads/{branch}":
                return commit
        raise FetchError(f"{name}: remote branch not found: {branch}")

    def resolve_remote_head(self, repo_url: str, name: str) -> str:
        output = self.ls_remote(repo_url, "HEAD")
        for line in output.splitlines():
            commit, ref = line.split("\t", 1)
            if ref == "HEAD":
                return commit
        raise FetchError(f"{name}: remote HEAD not found")

    def checkout_ref(self, target: Path, source: dict[str, Any], existing: bool) -> None:
        kind, value = ref_from_source(source)
        if kind == "commit":
            if existing:
                self.fetch_all(target)
            git(target, "checkout", "--detach", value, capture=False)
        elif kind == "tag":
            if existing:
                self.fetch_all(target)
            git(target, "checkout", "--detach", f"tags/{value}", capture=False)
        elif kind == "branch":
            self.fetch_all(target)
            remote_ref = f"origin/{value}"
            if git_ok(target, "rev-parse", "--verify", remote_ref):
                git(target, "checkout", "-B", value, remote_ref, capture=False)
            else:
                git(target, "checkout", value, capture=False)
        elif existing and self.update:
            git(target, "fetch", "origin", "HEAD", capture=False)
            git(target, "checkout", "--detach", "FETCH_HEAD", capture=False)

    def apply_patch_if_needed(self, target: Path, source: dict[str, Any]) -> None:
        patch_value = source.get("Patch")
        if not patch_value:
            return
        patch_path = self.repo_root / str(patch_value)
        if not patch_path.exists():
            raise FetchError(f"{source['Name']}: patch file not found: {patch_path}")
        git(target, "apply", str(patch_path), capture=False)

    def desired_state_spec(self, source: dict[str, Any]) -> dict[str, Any]:
        kind, value = ref_from_source(source)
        spec: dict[str, Any] = {
            "name": str(source["Name"]),
            "type": "git",
            "git": normalize_git_url(str(source["Git"])),
            "ref": {"kind": kind, "value": value},
        }
        patch_value = source.get("Patch")
        if patch_value:
            patch_path = self.repo_root / str(patch_value)
            spec["patch"] = {
                "path": str(patch_value).replace("\\", "/"),
                "sha256": hash_file(patch_path) if patch_path.exists() else None,
            }
        return spec

    def write_state(self, target: Path, source: dict[str, Any]) -> None:
        state_path = self.state_path(target)
        old_state = read_json(state_path)
        spec = self.desired_state_spec(source)
        commit = self.current_head(target)
        if old_state and old_state.get("spec") == spec and old_state.get("commit") == commit:
            return
        write_json_if_changed(
            state_path,
            {
                "schema_version": 1,
                "manager": "radray-fetch",
                "spec": spec,
                "commit": commit,
                "installed_at_utc": utc_now(),
            },
        )

    def state_path(self, target: Path) -> Path:
        return self.target_root / ".radray-state" / f"{target.name}.json"

    def current_head(self, target: Path) -> str:
        return git(target, "rev-parse", "HEAD")

    def tracked_status(self, target: Path) -> str:
        return git(target, "status", "--porcelain", "--untracked-files=no")

    def try_tag_commit(self, target: Path, tag: str) -> str | None:
        ref = f"refs/tags/{tag}^{{commit}}"
        if not git_ok(target, "rev-parse", "--verify", ref):
            return None
        return git(target, "rev-parse", ref)

    def is_mutable_ref(self, source: dict[str, Any]) -> bool:
        kind, _ = ref_from_source(source)
        return kind in {"branch", "default"}


class SdkArtifactFetcher:
    def __init__(
        self,
        repo_root: Path,
        sdk_root: Path,
        only: set[str] | None = None,
        force: bool = False,
    ) -> None:
        self.repo_root = repo_root.resolve()
        self.sdk_root = sdk_root.resolve()
        self.only = only or set()
        self.force = force

    def fetch_manifest(self, manifest: dict[str, Any]) -> None:
        artifacts = manifest.get("Artifacts") or []
        if not isinstance(artifacts, list):
            raise FetchError("manifest field Artifacts must be an array")

        current_platform, current_arch = current_triplet()
        note(f"host triplet: {current_platform}-{current_arch}")
        seen: set[str] = set()

        for artifact in artifacts:
            if not isinstance(artifact, dict):
                raise FetchError("Artifacts entries must be objects")
            name = str(artifact.get("Name", "")).strip()
            if not name:
                raise FetchError("Artifacts entry is missing Name")
            if self.only and name not in self.only:
                continue

            info = self.match_artifact(artifact, current_platform, current_arch)
            if info is None:
                note(f"{name}: no artifact for {current_platform}-{current_arch}, skipping")
                continue
            if name in seen:
                raise FetchError(f"duplicate SDK artifact name for current triplet: {name}")
            seen.add(name)
            self.fetch_one(info)

    def status_manifest(self, manifest: dict[str, Any]) -> int:
        artifacts = sdk_artifacts(manifest, self.only)
        if not artifacts:
            note("no SDK artifacts matched")
            return 0

        current_platform, current_arch = current_triplet()
        problem_count = 0
        for artifact in artifacts:
            name = str(artifact["Name"])
            info = self.match_artifact(artifact, current_platform, current_arch)
            if info is None:
                print(f"{name:24} skipped         no artifact for {current_platform}-{current_arch}")
                continue
            status, detail, problem = self.status_one(info)
            if problem:
                problem_count += 1
            print(f"{name:24} {status:14} {detail}")
        return problem_count

    def check_release_updates_manifest(self, manifest: dict[str, Any]) -> int:
        artifacts = sdk_artifacts(manifest, self.only)
        if not artifacts:
            note("no SDK artifacts matched")
            return 0

        update_count = 0
        for artifact in artifacts:
            name = str(artifact["Name"])
            version = str(artifact.get("Version", "")).strip()
            source = github_release_source_from_url_template(str(artifact.get("Url", "")))
            if source is None:
                print(f"{name}: skipped, URL is not a GitHub release asset template")
                continue

            current_tag = release_tag_from_version(source.tag_template, version)
            try:
                release = github_latest_release(source.repo)
            except FetchError as exc:
                print(f"{name}: failed to query latest GitHub release: {exc}", file=sys.stderr)
                continue
            latest_version = version_from_release_tag(source.tag_template, release.tag_name)
            if latest_version is None:
                print(
                    f"{name}: latest release tag {release.tag_name} does not match URL tag template "
                    f"{source.tag_template}"
                )
                continue
            if current_tag == release.tag_name:
                print(f"{name}: up to date ({version})")
                continue

            update_count += 1
            print(f"{name}: update available ({version} -> {latest_version}, tag {release.tag_name})")
            print_release_note(release)
        return update_count

    def update_release_manifest(
        self,
        manifest_path: Path,
        manifest: dict[str, Any],
        requested_tag: str | None = None,
    ) -> None:
        artifacts = sdk_artifacts(manifest, self.only)
        if not artifacts:
            note("no SDK artifacts matched")
            return
        if requested_tag and len(artifacts) != 1:
            raise FetchError("updating to a specific tag requires exactly one SDK selected with --only")

        changed = False
        install_artifacts: list[dict[str, Any]] = []
        for artifact in artifacts:
            name = str(artifact["Name"])
            source = github_release_source_from_url_template(str(artifact.get("Url", "")))
            if source is None:
                warn(f"{name}: skipped, URL is not a GitHub release asset template")
                continue

            release: GitHubRelease
            latest_version: str | None
            if requested_tag:
                release_tag, requested_version = normalize_release_tag_request(source.tag_template, requested_tag)
                release = github_release_by_tag(source.repo, release_tag)
                latest_version = requested_version or version_from_release_tag(source.tag_template, release.tag_name)
            else:
                release = github_latest_release(source.repo)
                latest_version = version_from_release_tag(source.tag_template, release.tag_name)

            if latest_version is None:
                raise FetchError(
                    f"{name}: release tag {release.tag_name} does not match URL tag template {source.tag_template}"
                )

            old_version = str(artifact.get("Version", "")).strip()
            if old_version == latest_version:
                note(f"{name}: already uses {latest_version}")
            else:
                artifact["Version"] = latest_version
                note(f"{name}: manifest updated {old_version} -> {latest_version}")
                print_release_note(release)
                self.update_artifact_hashes(artifact)
                changed = True
            install_artifacts.append(artifact)

        if not install_artifacts:
            note("nothing to update")
            return
        if changed:
            write_manifest_if_changed(manifest_path, manifest)
        else:
            note("manifest already up to date")
        self.install_updated_artifacts(install_artifacts)

    def install_updated_artifacts(self, artifacts: list[dict[str, Any]]) -> None:
        current_platform, current_arch = current_triplet()
        note(f"host triplet: {current_platform}-{current_arch}")
        for artifact in artifacts:
            info = self.match_artifact(artifact, current_platform, current_arch)
            name = str(artifact["Name"])
            if info is None:
                note(f"{name}: no artifact for {current_platform}-{current_arch}, skipping")
                continue
            self.fetch_one(info)

    def update_artifact_hashes(self, artifact: dict[str, Any]) -> None:
        name = str(artifact["Name"])
        triplets = artifact.get("Triplets")
        if not isinstance(triplets, list) or not triplets:
            raise FetchError(f"{name}: missing Triplets")
        for triplet in triplets:
            if not isinstance(triplet, dict):
                continue
            info = dict(artifact)
            info.update(triplet)
            url = expand_url(str(info.get("Url", "")), info)
            if not url:
                raise FetchError(f"{name}: missing Url")
            note(f"{name}: hashing {triplet.get('Platform', '')}-{triplet.get('Arch', '')} asset")
            triplet["Hash"] = hash_url(url, self.repo_root)

    def match_artifact(
        self,
        artifact: dict[str, Any],
        current_platform: str,
        current_arch: str,
    ) -> dict[str, Any] | None:
        triplets = artifact.get("Triplets")
        if not isinstance(triplets, list) or not triplets:
            raise FetchError(f"{artifact.get('Name', '<unknown>')}: missing Triplets")

        outer = {key: value for key, value in artifact.items() if key != "Triplets"}
        for triplet in triplets:
            if not isinstance(triplet, dict):
                continue
            if triplet.get("Platform") == current_platform and triplet.get("Arch") == current_arch:
                merged = dict(outer)
                merged.update(triplet)
                return merged
        return None

    def fetch_one(self, info: dict[str, Any]) -> None:
        name = str(info["Name"])
        version = str(info.get("Version", "")).strip()
        if not version:
            raise FetchError(f"{name}: missing Version")

        url = expand_url(str(info.get("Url", "")), info)
        if not url:
            raise FetchError(f"{name}: missing Url")
        archive_name = str(info.get("ArchiveName") or archive_name_from_url(url))
        expected_hash = str(info.get("Hash") or "").strip().lower()
        if info.get("EnforceHash") and not expected_hash:
            raise FetchError(f"{name}: EnforceHash is true but Hash is missing")

        artifact_root = self.sdk_root / name
        archive_path = artifact_root / archive_name
        extract_dir = artifact_root / "extracted"
        stamp_file = artifact_root / ".done"

        note(f"{name}: resolving v{version}")
        state = read_json(artifact_root / ".radray-sdk.json")
        cached = archive_path.is_file() and (not expected_hash or hash_file(archive_path).lower() == expected_hash)
        if (not self.force and cached and stamp_file.is_file() and extract_dir.is_dir()
                and state == self.expected_state(info, archive_name, url)
                and self.package_error(extract_dir, info) is None):
            self.write_state(artifact_root, info, archive_name, url)
            self.prune_legacy_version_roots(artifact_root)
            note(f"{name}: already installed at requested version")
            return

        artifact_root.mkdir(parents=True, exist_ok=True)
        with tempfile.TemporaryDirectory(dir=artifact_root) as temporary:
            staging = Path(temporary)
            if not cached:
                note(f"{name}: downloading {url}")
                download = staging / archive_name
                download_file(url, download, self.repo_root)
                if expected_hash:
                    self.verify_hash(download, expected_hash)
                download.replace(archive_path)
            else:
                note(f"{name}: archive already downloaded")
            extracted = staging / "extracted"
            extracted.mkdir()
            extract_archive(archive_path, extracted)
            error = self.package_error(extracted, info)
            if error:
                raise FetchError(error)
            stamp_file.unlink(missing_ok=True)
            if extract_dir.exists():
                safe_rmtree(extract_dir, artifact_root)
            extracted.rename(extract_dir)
        self.write_state(artifact_root, info, archive_name, url)
        stamp_file.touch()
        self.prune_legacy_version_roots(artifact_root)
        note(f"{name}: installed v{version}")

    def status_one(self, info: dict[str, Any]) -> tuple[str, str, bool]:
        name = str(info["Name"])
        version = str(info.get("Version", "")).strip()
        if not version:
            raise FetchError(f"{name}: missing Version")

        url = expand_url(str(info.get("Url", "")), info)
        if not url:
            raise FetchError(f"{name}: missing Url")
        archive_name = str(info.get("ArchiveName") or archive_name_from_url(url))
        expected_hash = str(info.get("Hash") or "").strip().lower()
        if info.get("EnforceHash") and not expected_hash:
            raise FetchError(f"{name}: EnforceHash is true but Hash is missing")

        artifact_root = self.sdk_root / name
        archive_path = artifact_root / archive_name
        extract_dir = artifact_root / "extracted"
        stamp_file = artifact_root / ".done"

        detail = f"v{version}"
        if not stamp_file.exists() or not extract_dir.exists():
            return "missing", f"{detail} is not installed", True
        if read_json(artifact_root / ".radray-sdk.json") != self.expected_state(info, archive_name, url):
            return "version-mismatch", f"{detail} extraction identity differs; run restore", True
        if not archive_path.exists():
            return "archive-missing", f"{detail} archive is missing: {archive_name}", True
        if expected_hash:
            actual_hash = hash_file(archive_path).lower()
            if actual_hash != expected_hash:
                return "hash-mismatch", f"{detail} hash mismatch", True
        error = self.package_error(extract_dir, info)
        if error:
            return "invalid", error, True
        return "ok", detail, False

    def verify_hash(self, path: Path, expected_hash: str) -> None:
        actual_hash = hash_file(path).lower()
        if actual_hash != expected_hash.lower():
            raise FetchError(
                f"hash mismatch for {path}\n"
                f"  expected: {expected_hash}\n"
                f"  actual:   {actual_hash}"
            )

    def package_error(self, extract_dir: Path, info: dict[str, Any]) -> str | None:
        for value in info.get("ValidationFiles") or []:
            if not (extract_dir / str(value)).is_file():
                return f"{info['Name']}: extracted package is missing {value}"
        for value in info.get("Executables") or []:
            path = extract_dir / str(value)
            if not path.is_file() or not os.access(path, os.X_OK):
                return f"{info['Name']}: extracted executable is missing or not executable: {value}"
        return None

    def expected_state(self, info: dict[str, Any], archive_name: str, url: str) -> dict[str, Any]:
        return {
            "schema_version": 1,
            "manager": "radray-fetch",
            "name": str(info["Name"]),
            "version": str(info["Version"]),
            "platform": str(info.get("Platform", "")),
            "arch": str(info.get("Arch", "")),
            "url": url,
            "archive_name": archive_name,
            "hash": str(info.get("Hash") or "").lower(),
        }

    def write_state(self, artifact_root: Path, info: dict[str, Any], archive_name: str, url: str) -> None:
        write_json_if_changed(artifact_root / ".radray-sdk.json", self.expected_state(info, archive_name, url))

    def prune_legacy_version_roots(self, artifact_root: Path) -> None:
        for child in artifact_root.iterdir():
            if child.is_dir() and child.name.startswith("v"):
                safe_rmtree(child, self.sdk_root)
                note(f"{artifact_root.name}: removed legacy directory {child.name}")


def current_triplet() -> tuple[str, str]:
    if sys.platform.startswith("win"):
        host_platform = "windows"
    elif sys.platform == "darwin":
        host_platform = "macos"
    elif sys.platform.startswith("linux"):
        host_platform = "linux"
    else:
        host_platform = "unknown"

    machine = platform.machine().lower()
    arch_map = {
        "amd64": "x64",
        "x86_64": "x64",
        "arm64": "arm64",
        "aarch64": "arm64",
        "x86": "x86",
        "i386": "x86",
        "i686": "x86",
    }
    return host_platform, arch_map.get(machine, "unknown")


def expand_url(template: str, values: dict[str, Any]) -> str:
    url = template
    for key, value in values.items():
        url = url.replace(f"{{{key}}}", str(value))
    return url


def archive_name_from_url(url: str) -> str:
    parsed = urllib.parse.urlparse(url)
    name = Path(urllib.parse.unquote(parsed.path)).name
    if not name:
        raise FetchError(f"cannot infer archive name from URL: {url}")
    return name


def download_file(url: str, output: Path, repo_root: Path | None = None) -> None:
    output.parent.mkdir(parents=True, exist_ok=True)
    if is_local_url(url):
        source = local_path_from_url(repo_root or Path.cwd(), url)
        if not source.is_file():
            raise FetchError(f"local SDK archive not found: {source}")
        shutil.copyfile(source, output)
        return
    with urllib.request.urlopen(url) as response:
        with output.open("wb") as file:
            shutil.copyfileobj(response, file)


def extract_archive(archive_path: Path, extract_dir: Path) -> None:
    if archive_path.suffix.lower() != ".zip":
        raise FetchError(f"unsupported archive type: {archive_path}")
    with zipfile.ZipFile(archive_path) as archive:
        for member in archive.infolist():
            path = Path(archive.extract(member, extract_dir))
            if os.name == "posix" and member.create_system == 3 and not member.is_dir():
                execute = (member.external_attr >> 16) & 0o111
                if execute:
                    path.chmod(path.stat().st_mode | execute)
