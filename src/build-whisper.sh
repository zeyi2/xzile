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

# Cache the encoder output across whisper_lang_auto_detect() and
# whisper_full() for the same mel spectrogram, offset and audio_ctx,
# avoiding a duplicate 32-layer encoder pass on every transcription.
if [ ! -f "$src/.patched-enc-cache" ]; then
	patch -d "$src" -p1 <<'PATCH'
--- a/src/whisper.cpp
+++ b/src/whisper.cpp
@@ -932,6 +932,9 @@ struct whisper_state {
     // [EXPERIMENTAL] speed-up techniques
     int32_t exp_n_audio_ctx = 0; // 0 - use default
 
+    bool    enc_cached        = false;
+    int     enc_cached_offset = -1;
+    int     enc_cached_n_ctx  = -1;
     whisper_vad_context * vad_context = nullptr;
 
     struct vad_segment_info {
@@ -2408,6 +2411,12 @@ static bool whisper_encode_internal(
                    void * abort_callback_data) {
     const int64_t t_start_us = ggml_time_us();
 
+    const int enc_n_ctx = wstate.exp_n_audio_ctx > 0 ? wstate.exp_n_audio_ctx : wctx.model.hparams.n_audio_ctx;
+    if (wstate.enc_cached && wstate.enc_cached_offset == mel_offset && wstate.enc_cached_n_ctx == enc_n_ctx) {
+        return !(abort_callback && abort_callback(abort_callback_data));
+    }
+    wstate.enc_cached = false;
+
     // conv
     {
         auto & sched = wstate.sched_conv.sched;
@@ -2515,7 +2524,13 @@ static bool whisper_encode_internal(
     wstate.t_encode_us += ggml_time_us() - t_start_us;
     wstate.n_encode++;
 
-    return !(abort_callback && abort_callback(abort_callback_data));
+    if (abort_callback && abort_callback(abort_callback_data)) {
+        return false;
+    }
+    wstate.enc_cached        = true;
+    wstate.enc_cached_offset = mel_offset;
+    wstate.enc_cached_n_ctx  = enc_n_ctx;
+    return true;
 }
 
 static struct ggml_cgraph * whisper_build_graph_decoder(
@@ -4008,6 +4023,7 @@ void whisper_free_context_params(struct whisper_context_params * params) {
 }
 
 int whisper_pcm_to_mel_with_state(struct whisper_context * ctx, struct whisper_state * state, const float * samples, int n_samples, int n_threads) {
+    state->enc_cached = false;
     if (!log_mel_spectrogram(*state, samples, n_samples, WHISPER_SAMPLE_RATE, WHISPER_N_FFT, WHISPER_HOP_LENGTH, ctx->model.filters.n_mel, n_threads, ctx->model.filters, false, state->mel)) {
         WHISPER_LOG_ERROR("%s: failed to compute mel spectrogram\n", __func__);
         return -1;
@@ -4031,6 +4047,7 @@ int whisper_set_mel_with_state(
         return -1;
     }
 
+    state->enc_cached    = false;
     state->mel.n_len     = n_len;
     state->mel.n_len_org = n_len;
     state->mel.n_mel     = n_mel;
PATCH
	touch "$src/.patched-enc-cache"
fi

have_vulkan () {
	[ "${WHISPER_VULKAN:-1}" != 0 ] || return 1
	command -v glslc >/dev/null 2>&1 || return 1
	vk_hdr=0
	for d in /usr/include /usr/local/include "${VULKAN_SDK:-}/include"; do
		[ -f "$d/vulkan/vulkan.hpp" ] && vk_hdr=1 && break
	done
	[ "$vk_hdr" = 1 ] || return 1
	for d in /usr/share/cmake /usr/lib/cmake /usr/local/share/cmake /usr/local/lib/cmake "${VULKAN_SDK:-}/share/cmake"; do
		[ -f "$d/SPIRV-Headers/SPIRV-HeadersConfig.cmake" ] && return 0
	done
	return 1
}

build=$dir/build
case $(uname -s) in
Darwin)	platform="-DGGML_METAL=ON -DGGML_METAL_EMBED_LIBRARY=ON -DGGML_BLAS=OFF" ;;
*)
	if have_vulkan; then
		platform="-DGGML_METAL=OFF -DGGML_BLAS=OFF -DGGML_LLAMAFILE=ON -DGGML_VULKAN=ON"
	else
		platform="-DGGML_METAL=OFF -DGGML_BLAS=OFF -DGGML_LLAMAFILE=ON -DGGML_VULKAN=OFF"
	fi
	;;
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
	ggml/src/ggml-metal/libggml-metal.a ggml/src/ggml-vulkan/libggml-vulkan.a \
	ggml/src/libggml-base.a; do
	[ -f "$build/$lib" ] && libs="$libs $build/$lib"
done
if [ -f "$build/ggml/src/ggml-vulkan/libggml-vulkan.a" ]; then
	vk_libs=$(pkg-config --libs vulkan 2>/dev/null || echo -lvulkan)
	libs="$libs $vk_libs"
fi
if [ "$(uname -s)" = Darwin ]; then
	case $libs in
	*libggml-metal.a*) ;;
	*) echo "build-whisper.sh: whisper.cpp was built without Metal" >&2; exit 1 ;;
	esac
fi
echo "$libs" > "$dir/whisper-libs"
