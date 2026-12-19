#!/bin/bash
set -euo pipefail

project_root="$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)"
backend="$project_root/build/Blaze"

if [[ ! -x "$backend" ]]; then
  echo "Backend executable not found: $backend" >&2
  exit 1
fi

target="$(rustc -vV | sed -n 's/^host: //p')"

case "$target" in
  aarch64-apple-darwin) arch="arm64" ;;
  x86_64-apple-darwin) arch="x86_64" ;;
  *) echo "Unsupported Rust host target: $target" >&2; exit 1 ;;
esac

if ! lipo -verify_arch "$arch" "$backend"; then
  echo "Backend does not contain architecture: $arch" >&2
  exit 1
fi

openssl_prefix="$(brew --prefix openssl@3)"
cares_prefix="$(brew --prefix c-ares)"
jsoncpp_prefix="$(brew --prefix jsoncpp)"
brotli_prefix="$(brew --prefix brotli)"

libraries=(
  "$openssl_prefix/lib/libssl.3.dylib"
  "$openssl_prefix/lib/libcrypto.3.dylib"
  "$cares_prefix/lib/libcares.2.dylib"
  "$jsoncpp_prefix/lib/libjsoncpp.27.dylib"
  "$brotli_prefix/lib/libbrotlidec.1.dylib"
  "$brotli_prefix/lib/libbrotlienc.1.dylib"
  "$brotli_prefix/lib/libbrotlicommon.1.dylib"
)

for library in "${libraries[@]}"; do
  if [[ ! -f "$library" ]] || ! lipo -verify_arch "$arch" "$library"; then
    echo "Missing or incompatible library: $library" >&2
    exit 1
  fi
done

printf '%s\n' "$openssl_prefix" "$cares_prefix" "$jsoncpp_prefix" "$brotli_prefix"

echo "Rust host target: $target"

echo "Project root: $project_root"
echo "Backend: $backend"

backend_dependencies="$(otool -arch "$arch" -L "$backend" | sed '1d; s/^[[:space:]]*//; s/ (compatibility version.*//')"

while IFS= read -r dependency; do
  case "$dependency" in
    /usr/lib/*|/System/Library/*) continue ;;
  esac

  found=false
  for library in "${libraries[@]}"; do
    if [[ "$dependency" == "$library" ]]; then
      found=true
      break
    fi
  done

  if [[ "$found" == false ]]; then
    echo "Unexpected backend dependency: $dependency" >&2
    exit 1
  fi
done <<< "$backend_dependencies"

for library in "${libraries[@]}"; do
  dependencies="$(otool -arch "$arch" -L "$library" | sed '1,2d; s/^[[:space:]]*//; s/ (compatibility version.*//')"

  while IFS= read -r dependency; do
    case "$dependency" in
      ""|/usr/lib/*|/System/Library/*) continue ;;
    esac

    found=false
    for candidate in "${libraries[@]}"; do
      case "$dependency" in
        /*)
          if [[ -e "$dependency" && "$dependency" -ef "$candidate" &&
                "${dependency##*/}" == "${candidate##*/}" ]]; then
            found=true
          fi
          ;;
        @rpath/*|@loader_path/*|@executable_path/*)
          if [[ "${dependency##*/}" == "${candidate##*/}" ]]; then
            found=true
          fi
          ;;
      esac
      [[ "$found" == true ]] && break
    done

    if [[ "$found" == false ]]; then
      echo "Unexpected dependency in $library: $dependency" >&2
      exit 1
    fi
  done <<< "$dependencies"
done

echo "Dependency checks passed."

workdir="$(mktemp -d /tmp/blaze-macos.XXXXXXXX)"
readonly workdir
trap 'rm -rf -- "$workdir"' EXIT

echo "Temporary workspace: $workdir"

exiftool_version="13.69"
exiftool_checksum="6426f72d4c1e4f5893f0d00da7b4131512c31722bed07fc15f189f50b2c9af36"
archive_name="Image-ExifTool-$exiftool_version.tar.gz"
cache_dir="$project_root/build/dependencies"
archive="$cache_dir/$archive_name"

verify_archive() {
  local checksum
  checksum="$(shasum -a 256 "$1" | awk '{print $1}')"
  if [[ "$checksum" != "$exiftool_checksum" ]]; then
    echo "ExifTool archive checksum mismatch: $1" >&2
    return 1
  fi
}

if [[ -L "$archive" || ( -e "$archive" && ! -f "$archive" ) ]]; then
  echo "Invalid ExifTool cache entry: $archive" >&2
  exit 1
fi

if [[ ! -f "$archive" ]]; then
  curl -fL "https://sourceforge.net/projects/exiftool/files/$archive_name/download" \
    -o "$workdir/$archive_name"
  verify_archive "$workdir/$archive_name"
  mkdir -p "$cache_dir"
  cp -n "$workdir/$archive_name" "$archive"
fi
verify_archive "$archive"

tar -xzf "$archive" -C "$workdir"
distribution="$workdir/Image-ExifTool-$exiftool_version"
mkdir -p "$workdir/exiftool"
cp "$distribution/exiftool" "$workdir/exiftool/exiftool.pl"
cp -R "$distribution/lib" "$workdir/exiftool/lib"
cp "$distribution/README" "$workdir/exiftool/README"
cp "$project_root/frontend/scripts/exiftool-macos.sh" "$workdir/exiftool/exiftool"
chmod u+x "$workdir/exiftool/exiftool"

actual_version="$(env -i HOME="$workdir" PATH=/usr/bin:/bin "$workdir/exiftool/exiftool" -ver)"
if [[ "$actual_version" != "$exiftool_version" ]]; then
  echo "Unexpected bundled ExifTool version: $actual_version" >&2
  exit 1
fi
echo "Verified bundled ExifTool $actual_version."

mkdir -p "$workdir/licenses"
cp -L "$openssl_prefix/LICENSE.txt" "$workdir/licenses/OpenSSL.txt"
cp -L "$cares_prefix/LICENSE.md" "$workdir/licenses/c-ares.txt"
cp -L "$jsoncpp_prefix/LICENSE" "$workdir/licenses/JsonCpp.txt"
cp -L "$brotli_prefix/LICENSE" "$workdir/licenses/Brotli.txt"
cp "$project_root/build/_deps/drogon-src/LICENSE" "$workdir/licenses/Drogon.txt"
cp "$project_root/build/_deps/drogon-src/trantor/License" "$workdir/licenses/Trantor.txt"
cp "$project_root/build/_deps/nlohmann_json-src/LICENSE.MIT" "$workdir/licenses/nlohmann-json.txt"

mkdir -p "$workdir/macos-libs"
cp "$backend" "$workdir/blaze"

for library in "${libraries[@]}"; do
  cp -L "$library" "$workdir/macos-libs/"
done

echo "Copied backend and libraries to temporary workspace."

for library in "${libraries[@]}"; do
  install_name_tool -change "$library" \
    "@loader_path/../Resources/macos-libs/${library##*/}" \
    "$workdir/blaze"
done

echo "Updated backend library paths."

for library in "${libraries[@]}"; do
  copied="$workdir/macos-libs/${library##*/}"
  dependencies="$(otool -arch "$arch" -L "$copied" | sed '1,2d; s/^[[:space:]]*//; s/ (compatibility version.*//')"

  install_name_tool -id "@loader_path/${library##*/}" "$copied"

  while IFS= read -r dependency; do
    case "$dependency" in
      ""|/usr/lib/*|/System/Library/*) continue ;;
    esac

    if [[ ! -f "$workdir/macos-libs/${dependency##*/}" ]]; then
      echo "Missing staged dependency: $dependency" >&2
      exit 1
    fi

    install_name_tool -change "$dependency" \
      "@loader_path/${dependency##*/}" "$copied"
  done <<< "$dependencies"
done

echo "Updated library dependency paths."

codesign --force --sign - "$workdir/macos-libs/"*.dylib "$workdir/blaze"
echo "Signed temporary files."

mkdir -p "$workdir/Contents/MacOS" "$workdir/Contents/Resources"
cp "$workdir/blaze" "$workdir/Contents/MacOS/blaze"
cp -R "$workdir/macos-libs" "$workdir/Contents/Resources/macos-libs"

if output="$("$workdir/Contents/MacOS/blaze" --help 2>&1)"; then
  echo "Unexpected success from --help" >&2
  exit 1
else
  status=$?
fi

if [[ "$status" -ne 1 || "$output" != "Usage: Blaze [--data-dir <absolute-path>]" ]]; then
  echo "Backend failed to load correctly: $output" >&2
  exit 1
fi

echo "Bundle-layout loading test passed."

staging="$project_root/frontend/src-tauri/binaries"

if [[ -L "$staging" || -L "$staging/release" || -L "$staging/macos-libs" ]]; then
  echo "Refusing to stage through a symlink: $staging" >&2
  exit 1
fi
mkdir -p "$staging/release" "$staging/macos-libs"

shopt -s nullglob dotglob
for existing in "$staging/macos-libs/"*; do
  known=false
  for library in "${libraries[@]}"; do
    if [[ "${existing##*/}" == "${library##*/}" ]]; then
      known=true
      break
    fi
  done

  if [[ "$known" != true || ! -f "$existing" || -L "$existing" ]]; then
    echo "Unexpected staging item: $existing" >&2
    exit 1
  fi
done
shopt -u nullglob dotglob

exiftool_staging="$staging/exiftool-$exiftool_version"
if [[ -L "$exiftool_staging" || ( -e "$exiftool_staging" && ! -d "$exiftool_staging" ) ]]; then
  echo "Invalid ExifTool staging location: $exiftool_staging" >&2
  exit 1
fi
if [[ -d "$exiftool_staging" ]]; then
  if ! diff -qr "$workdir/exiftool" "$exiftool_staging" || [[ ! -x "$exiftool_staging/exiftool" ]]; then
    echo "Existing ExifTool staging differs; inspect it before removing or replacing it: $exiftool_staging" >&2
    exit 1
  fi
else
  cp -R "$workdir/exiftool" "$exiftool_staging"
fi

license_staging="$staging/macos-licenses"
if [[ -L "$license_staging" || ( -e "$license_staging" && ! -d "$license_staging" ) ]]; then
  echo "Invalid license staging location: $license_staging" >&2
  exit 1
fi
mkdir -p "$license_staging"
shopt -s nullglob dotglob
for existing in "$license_staging/"*; do
  expected="$workdir/licenses/${existing##*/}"
  if [[ -L "$existing" || ! -f "$existing" || ! -f "$expected" ]] ||
    ! cmp -s "$expected" "$existing"; then
    echo "Existing license staging differs; inspect it before removing or replacing it: $existing" >&2
    exit 1
  fi
done
shopt -u nullglob dotglob
for expected in "$workdir/licenses/"*; do
  destination="$license_staging/${expected##*/}"
  if [[ ! -e "$destination" && ! -L "$destination" ]]; then
    cp -n "$expected" "$destination"
  fi
  if [[ -L "$destination" || ! -f "$destination" ]] || ! cmp -s "$expected" "$destination"; then
    echo "Unable to stage license safely: $destination" >&2
    exit 1
  fi
done

sidecar="$staging/release/blaze-$target"
if [[ -L "$sidecar" || ( -e "$sidecar" && ! -f "$sidecar" ) ]]; then
  echo "Invalid sidecar staging location: $sidecar" >&2
  exit 1
fi
if [[ -e "$sidecar" ]]; then
  chmod u+w "$sidecar"
fi
cp "$workdir/blaze" "$sidecar"
for library in "${libraries[@]}"; do
  name="${library##*/}"
  destination="$staging/macos-libs/$name"

  if [[ -L "$destination" ]]; then
    echo "Refusing to overwrite symlink: $destination" >&2
    exit 1
  fi
  if [[ -e "$destination" ]]; then
    chmod u+w "$destination"
  fi

  cp "$workdir/macos-libs/$name" "$destination"
  chmod u+w "$destination"
done

echo "Release sidecar and libraries staged."
