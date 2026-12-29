#!/usr/bin/env python3
"""Decide per platform what a lobster-build run may publish, and publish it.

    publish.py no-runner <platform>
    publish.py publish <tag> <rolling|release|test|dry-run> <dir-with-archives>

A green platform is published with this commit. A platform whose jobs never got
a runner keeps the archive of the last release and VERSIONS.json says so. A
platform that ran and failed blocks everything. Needs GH_TOKEN,
GITHUB_REPOSITORY, GITHUB_RUN_ID and GITHUB_SHA.
"""
import datetime
import hashlib
import json
import os
import subprocess
import sys
from pathlib import Path

ARCHIVES = {
    "linux-x86_64": "lobster-qemu-linux-x86_64.tar.gz",
    "linux-aarch64": "lobster-qemu-linux-aarch64.tar.gz",
    "macos-arm64": "lobster-qemu-macos-arm64.tar.gz",
    "windows-x86_64": "lobster-qemu-windows-x86_64.zip",
}
GREEN, NO_RUNNER, FAILED = "green", "no-runner", "failed"
VERSIONS, SUMS = "VERSIONS.json", "SHA256SUMS"
SHORT = 7


def gh(*args, check=True):
    done = subprocess.run(["gh", *args], check=check, capture_output=True, text=True)
    return done.stdout if done.returncode == 0 else None


def platform_state(jobs, platform):
    """State of one platform from the run's jobs (the retry job included)."""
    mine = [j for j in jobs if j["name"] in (platform, f"{platform} (retry)")]
    if any(j["conclusion"] == "success" for j in mine):
        return GREEN
    # A job that was never acquired by a runner has no steps.
    if any(j.get("steps") and j["conclusion"] != "skipped" for j in mine):
        return FAILED
    return NO_RUNNER


def run_jobs():
    repo, run = os.environ["GITHUB_REPOSITORY"], os.environ["GITHUB_RUN_ID"]
    out = gh("api", "--paginate", f"repos/{repo}/actions/runs/{run}/jobs?filter=latest&per_page=100",
             "--jq", ".jobs[] | {name, conclusion, steps: (.steps | length)}")
    return [json.loads(line) for line in out.splitlines()]


def sha256(path):
    digest = hashlib.sha256()
    with open(path, "rb") as handle:
        for chunk in iter(lambda: handle.read(1 << 20), b""):
            digest.update(chunk)
    return digest.hexdigest()


def previous_versions(tag, directory):
    """VERSIONS.json of the last release; for an older release, rebuilt from it."""
    repo = os.environ["GITHUB_REPOSITORY"]
    info = gh("release", "view", tag, "--repo", repo, "--json",
              "targetCommitish,publishedAt,assets", check=False)
    if info is None:
        return {}
    info = json.loads(info)
    names = {a["name"] for a in info["assets"]}
    if VERSIONS in names:
        gh("release", "download", tag, "--repo", repo, "--dir", str(directory),
           "--pattern", VERSIONS)
        return json.loads((directory / VERSIONS).read_text())["platforms"]
    return {p: {"archive": a, "commit": info["targetCommitish"], "date": info["publishedAt"]}
            for p, a in ARCHIVES.items() if a in names}


def keep_last(tag, entry, directory):
    """Download the last archive of a platform that got no runner."""
    gh("release", "download", tag, "--repo", os.environ["GITHUB_REPOSITORY"],
       "--dir", str(directory), "--pattern", entry["archive"], "--clobber")
    digest = sha256(directory / entry["archive"])
    if entry.get("sha256", digest) != digest:
        raise SystemExit(f"{entry['archive']}: sha256 differs from the last release")
    return {**entry, "sha256": digest,
            "note": "no runner for this build; archive kept from the earlier commit"}


def plan(states, previous, directory, commit, date, fetch):
    """The platforms map of VERSIONS.json; raises if anything blocks publishing."""
    failed = [p for p, state in states.items() if state == FAILED]
    if failed:
        raise SystemExit(f"nothing published: failed on {', '.join(failed)}")
    if GREEN not in states.values():
        raise SystemExit("nothing published: no platform was built")
    platforms = {}
    for platform, state in states.items():
        if state == GREEN:
            archive = ARCHIVES[platform]
            platforms[platform] = {"archive": archive, "commit": commit, "date": date,
                                   "sha256": sha256(directory / archive)}
        elif platform in previous:
            platforms[platform] = fetch(previous[platform])
    return platforms


def notes(platforms, states, commit):
    lines = [f"Self-contained qemu-system-aarch64 + qemu-img per platform, built at {commit}.", ""]
    for platform in ARCHIVES:
        entry = platforms.get(platform)
        if entry is None:
            lines.append(f"- {platform}: no archive (no runner, and none published before)")
        elif states[platform] == GREEN:
            lines.append(f"- {platform}: commit {entry['commit'][:SHORT]}")
        else:
            lines.append(f"- {platform}: OLDER, commit {entry['commit'][:SHORT]} "
                         f"of {entry['date']} (no runner this time)")
    return "\n".join(lines)


def write_files(directory, platforms, commit):
    (directory / VERSIONS).write_text(
        json.dumps({"commit": commit, "platforms": platforms}, indent=2) + "\n")
    assets = [e["archive"] for e in platforms.values()]
    (directory / SUMS).write_text("".join(
        f"{sha256(directory / name)}  {name}\n" for name in sorted([*assets, VERSIONS])))
    return [str(directory / name) for name in [*assets, VERSIONS, SUMS]]


def release(tag, assets, commit, body, prerelease):
    repo = os.environ["GITHUB_REPOSITORY"]
    gh("release", "delete", tag, "--repo", repo, "--cleanup-tag", "--yes", check=False)
    flags = ["--prerelease"] if prerelease else []
    gh("release", "create", tag, "--repo", repo, "--target", commit, *flags,
       "--title", f"LobsterOS QEMU ({tag}, {commit[:SHORT]})", "--notes", body, *assets)


def pin_tag(mode, commit):
    """The per-commit release; a test run never takes a real one's name."""
    return f"{'qemu-test' if mode == 'test' else 'qemu'}-{commit[:SHORT]}"


def publish(tag, mode, directory):
    commit = os.environ["GITHUB_SHA"]
    jobs = run_jobs()
    states = {p: platform_state(jobs, p) for p in ARCHIVES}
    print("states:", states)
    now = datetime.datetime.now(datetime.timezone.utc).strftime("%Y-%m-%dT%H:%M:%SZ")
    # A tag release has no earlier self; its fallback is the rolling one.
    source = "qemu-nightly"
    previous = previous_versions(source, directory)
    platforms = plan(states, previous, directory, commit, now,
                     lambda entry: keep_last(source, entry, directory))
    assets = write_files(directory, platforms, commit)
    body = notes(platforms, states, commit)
    print(body)
    if mode == "dry-run":
        return
    # The release named after the commit is what installers pin; a later run of
    # the same commit completes it.
    release(pin_tag(mode, commit), assets, commit, body, prerelease=True)
    release(tag, assets, commit, body, prerelease=mode != "release")


def main(argv):
    if argv[0] == "no-runner":
        print(f"no_runner={str(platform_state(run_jobs(), argv[1]) == NO_RUNNER).lower()}")
    else:
        publish(argv[1], argv[2], Path(argv[3]))


if __name__ == "__main__":
    main(sys.argv[1:])
