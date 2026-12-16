"""Resolve a Dice!Next release from published GitHub tags before building."""

import argparse
import re
import sys


TAG = re.compile(r"v(\d+)\.(\d+)\.(\d+)(?:-beta\.(\d+)|-(beta|pre)\((\d+)\))?")
EXPLICIT_VERSION = re.compile(
    r"v?(0|[1-9][0-9]*)\.(0|[1-9][0-9]*)\.(0|[1-9][0-9]*)(?:\((?P<build>[1-9][0-9]{0,4})\))?"
)
LEGACY = (3, 0, 0)


def resolve(tags, channel, run, explicit=""):
    releases = [match for tag in tags if (match := TAG.fullmatch(tag.strip()))]
    current = max([LEGACY, *(tuple(map(int, match.groups()[:3])) for match in releases)])
    legacy_build = max((int(match[4]) for match in releases if match[4] and tuple(map(int, match.groups()[:3])) == LEGACY), default=0)
    legacy = current == LEGACY and channel == "beta" and not explicit and legacy_build < 999
    if current == LEGACY and not legacy and channel != "stable":
        raise ValueError("Publish the first stable release, v3.0.1, before starting the new beta/pre channels.")

    stable_build = 0
    if legacy:
        version = current
    elif explicit:
        numeric = EXPLICIT_VERSION.fullmatch(explicit)
        if not numeric:
            raise ValueError("Expected X.Y.Z or stable X.Y.Z(build), optionally prefixed with v.")
        version = tuple(map(int, numeric.groups()[:3]))
        if version <= current:
            raise ValueError("The explicit version must be greater than the latest published version.")
        if numeric["build"]:
            # Old bundled Apps only compare builds. Use the same real build in
            # every binary and the manifest, while keeping the stable tag plain.
            stable_build = int(numeric["build"])
            # The build is also a 16-bit component of Windows VERSIONINFO.
            if channel != "stable" or stable_build > 65535:
                raise ValueError("An explicit build requires a stable release and a value from 1 to 65535.")
    else:
        major, minor, patch = current
        version = (major, minor + 1, 0) if patch >= 9 else (major, minor, patch + 1)

    number = ".".join(map(str, version))
    build = legacy_build + 1 if legacy else (stable_build if channel == "stable" else run)
    if channel != "stable" and build < 1:
        raise ValueError("A prerelease needs a positive build number.")
    if legacy:
        suffix = f"-beta.{build}"
    elif channel != "stable":
        suffix = f"-{channel}({build})"
    else:
        suffix = ""
    stem = number if channel == "stable" else f"{channel}-{number}-{build}"
    return {
        "version": number,
        "channel": "legacy-beta" if legacy else channel,
        "build": build,
        "tag": f"v{number}{suffix}",
        "stem": stem,
        "prerelease": str(channel != "stable" and not legacy).lower(),
        "manifest_prerelease": str(channel != "stable").lower(),
        "webview_apk": f"DiceNext-{stem}-arm64-webview.apk",
        "flutter_apk": f"DiceNext-App-{stem}-arm64.apk",
        "webview_apk_x86_64": f"DiceNext-{stem}-x86_64-webview.apk",
        "flutter_apk_x86_64": f"DiceNext-App-{stem}-x86_64.apk",
        "webview_apk_armv7": f"DiceNext-{stem}-armv7-webview.apk",
        "flutter_apk_armv7": f"DiceNext-App-{stem}-armv7.apk",
    }


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--channel", required=True, choices=("stable", "beta", "pre"))
    parser.add_argument("--run", required=True, type=int)
    parser.add_argument("--version", default="")
    args = parser.parse_args()
    try:
        release = resolve(sys.stdin, args.channel, args.run, args.version)
    except ValueError as error:
        parser.error(str(error))
    for key, value in release.items():
        print(f"{key}={value}")


if __name__ == "__main__":
    main()
