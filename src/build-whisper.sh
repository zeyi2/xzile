#!/bin/sh
# Fetch and build the pinned whisper.cpp for xzile-speech (make speech)
#
# Copyright (c) 2026 Zeyi2 <zeyi2@nekoarch.cc>
#
# This file is part of XZile.
#
# XZile is free software; you can redistribute it and/or modify it
# under the terms of the GNU General Public License as published by
# the Free Software Foundation; either version 3, or (at your option)
# any later version.
#
# XZile is distributed in the hope that it will be useful, but
# WITHOUT ANY WARRANTY; without even the implied warranty of
# MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the GNU
# General Public License for more details.
#
# You should have received a copy of the GNU General Public License
# along with this program; if not, see <https://www.gnu.org/licenses/>.

# Usage: build-whisper.sh DIR VERSION SHA256
#
# Downloads the release tarball of whisper.cpp VERSION into DIR (once),
# checks its SHA-256, and builds its static libraries there with CMake,
# with Metal on macOS. Writes DIR/whisper-libs, the libraries to link
# in order. CMAKE, CC and CXX choose the tools.

set -eu

dir=$1
version=$2
sum=$3
cmake=${CMAKE:-cmake}

command -v "$cmake" >/dev/null 2>&1 || {
	echo "build-whisper.sh: $cmake is needed to build whisper.cpp" >&2
	exit 1
}

mkdir -p "$dir"
tarball=$dir/whisper.cpp-$version.tar.gz
url=https://github.com/ggml-org/whisper.cpp/archive/refs/tags/v$version.tar.gz

sha256 () {
	if command -v sha256sum >/dev/null 2>&1; then
		sha256sum "$1" | cut -d' ' -f1
	else
		shasum -a 256 "$1" | cut -d' ' -f1
	fi
}

if [ ! -f "$tarball" ] || [ "$(sha256 "$tarball")" != "$sum" ]; then
	echo "Downloading whisper.cpp $version"
	rm -f "$tarball" "$tarball.part"
	curl --fail --location --silent --show-error --retry 3 --output "$tarball.part" "$url"
	got=$(sha256 "$tarball.part")
	if [ "$got" != "$sum" ]; then
		rm -f "$tarball.part"
		echo "build-whisper.sh: $url has SHA-256 $got, not $sum" >&2
		exit 1
	fi
	mv "$tarball.part" "$tarball"
fi

src=$dir/whisper.cpp-$version
if [ ! -f "$src/.unpacked" ]; then
	rm -rf "$src"
	(cd "$dir" && gzip -dc "whisper.cpp-$version.tar.gz" | tar -xf -)
	touch "$src/.unpacked"
fi

build=$dir/build
case $(uname -s) in
Darwin)	platform="-DGGML_METAL=ON -DGGML_METAL_EMBED_LIBRARY=ON -DGGML_BLAS=OFF" ;;
*)	platform="-DGGML_METAL=OFF -DGGML_BLAS=OFF" ;;
esac
# shellcheck disable=SC2086
"$cmake" -S "$src" -B "$build" -DCMAKE_BUILD_TYPE=Release \
	${CC:+-DCMAKE_C_COMPILER="$CC"} ${CXX:+-DCMAKE_CXX_COMPILER="$CXX"} \
	-DBUILD_SHARED_LIBS=OFF -DWHISPER_BUILD_EXAMPLES=OFF -DWHISPER_BUILD_TESTS=OFF \
	-DWHISPER_BUILD_SERVER=OFF -DWHISPER_CURL=OFF -DWHISPER_SDL2=OFF \
	-DGGML_OPENMP=OFF -DGGML_CCACHE=OFF $platform >"$dir/cmake.log" 2>&1 || {
	cat "$dir/cmake.log" >&2
	exit 1
}
jobs=$(getconf _NPROCESSORS_ONLN 2>/dev/null || echo 4)
"$cmake" --build "$build" --config Release --target whisper -j "$jobs"

libs=
for lib in src/libwhisper.a ggml/src/libggml.a ggml/src/libggml-cpu.a \
	ggml/src/ggml-metal/libggml-metal.a ggml/src/libggml-base.a; do
	[ -f "$build/$lib" ] && libs="$libs $build/$lib"
done
if [ "$(uname -s)" = Darwin ]; then
	case $libs in
	*libggml-metal.a*) ;;
	*) echo "build-whisper.sh: whisper.cpp was built without Metal" >&2; exit 1 ;;
	esac
fi
echo "$libs" > "$dir/whisper-libs"
