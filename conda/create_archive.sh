#!/usr/bin/env bash
set -euo pipefail

# macOS tar otherwise adds AppleDouble entries beside the source directory.
export COPYFILE_DISABLE=1

if [[ $# -ne 1 || ! $1 =~ ^[0-9]+\.[0-9]+\.[0-9]+$ ]]; then
    echo "Usage: $0 MAJOR.MINOR.PATCH" >&2
    exit 2
fi

version=$1
repo_dir=$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)
release_ref="refs/tags/v${version}"
git -C "$repo_dir" rev-parse --verify "${release_ref}^{commit}" >/dev/null

work_dir=$(mktemp -d)
trap 'rm -rf "$work_dir"' EXIT
package_dir="$work_dir/unicorn-$version"
mkdir -p "$package_dir"
git -C "$repo_dir" archive "$release_ref" | tar -xf - -C "$package_dir"

# Git archives omit submodule contents, so add the exact pinned klib commit.
klib_commit=$(git -C "$repo_dir" rev-parse "${release_ref}:src/klib")
klib_checkout=$(git -C "$repo_dir/src/klib" rev-parse HEAD)
if [[ "$klib_commit" != "$klib_checkout" ]]; then
    echo "src/klib must be checked out at $klib_commit" >&2
    exit 1
fi
mkdir -p "$package_dir/src/klib"
git -C "$repo_dir/src/klib" archive "$klib_commit" | tar -xf - -C "$package_dir/src/klib"

if ! grep -Fqx "#define VERSION \"$version\"" "$package_dir/src/version.h.in"; then
    echo "Release source version does not match v$version" >&2
    exit 1
fi

archive="$repo_dir/conda/v${version}.tar.gz"
tar -cf - -C "$work_dir" "unicorn-$version" | gzip -n > "$work_dir/v${version}.tar.gz"
mv "$work_dir/v${version}.tar.gz" "$archive"
shasum -a 256 "$archive"
