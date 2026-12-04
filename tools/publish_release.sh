#!/usr/bin/env bash
# Uploads the installers in dist/ to a GitHub release under fixed names, which
# are what the README's Download links point at
# (releases/latest/download/<name>): those links then always give the newest
# version without editing the README.
#
#   tools/publish_release.sh v1.2.0
#
# Uploads whichever of these exist for the version in CMakeLists.txt (made with
# tools/make_installer.ps1, tools/make_dmg.sh and tools/make_appimage.sh):
#   dist/DMImaging-Setup-<version>.exe           -> DMImaging-Setup-Windows-x64.exe
#   dist/DMImaging-<version>-macOS-arm64.dmg     -> DMImaging-macOS-arm64.dmg
#   dist/DMImaging-<version>-x86_64.AppImage     -> DMImaging-Linux-x86_64.AppImage
# An asset of the same name already on the release is replaced. Needs the GitHub
# CLI (gh), signed in.
set -euo pipefail

tag="${1:?usage: tools/publish_release.sh <tag>, e.g. v1.2.0}"
root="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
version="$(sed -n 's/^project(DMImaging VERSION \([0-9.]*\).*/\1/p' "$root/CMakeLists.txt")"
[[ "$tag" == "v$version" ]] || { echo "tag $tag does not match version $version in CMakeLists.txt" >&2; exit 1; }
gh release view "$tag" >/dev/null || { echo "no release $tag on GitHub (create it first)" >&2; exit 1; }

stage="$(mktemp -d)"
trap 'rm -rf "$stage"' EXIT
uploads=()
add() { # <file in dist> <fixed name>
    if [[ -f "$root/dist/$1" ]]; then
        cp "$root/dist/$1" "$stage/$2"
        uploads+=("$stage/$2")
        echo "  $1 -> $2"
    else
        echo "  (no dist/$1)"
    fi
}
echo "DM Imaging $version -> $tag"
add "DMImaging-Setup-$version.exe" "DMImaging-Setup-Windows-x64.exe"
add "DMImaging-$version-macOS-arm64.dmg" "DMImaging-macOS-arm64.dmg"
add "DMImaging-$version-x86_64.AppImage" "DMImaging-Linux-x86_64.AppImage"
[[ ${#uploads[@]} -gt 0 ]] || { echo "nothing to upload - build the installers first" >&2; exit 1; }
# The README links to all three files of the latest release by fixed name: a release with one missing has a dead
# download link. Publish all three together, or say PARTIAL=1 on purpose (e.g. for a draft release).
if [[ ${#uploads[@]} -lt 3 && "${PARTIAL:-0}" != "1" ]]; then
    echo "only ${#uploads[@]} of 3 installers are in dist/ - build the others, or run with PARTIAL=1 to upload anyway" >&2
    exit 1
fi
# checksums of exactly what is uploaded (docs/DEPLOYMENT.md promises a SHA-256 with each release)
(cd "$stage" && shasum -a 256 -- * > SHA256SUMS.txt)
uploads+=("$stage/SHA256SUMS.txt")
gh release upload "$tag" "${uploads[@]}" --clobber
echo "Uploaded ${#uploads[@]} file(s), including SHA256SUMS.txt."
