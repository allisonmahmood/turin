#!/usr/bin/env bash
# Builds the ffmpeg and ffprobe that Turin.app carries: arm64, macOS 15 and later, nothing but the
# system's libraries. The licence is the LGPL: no GPL part is enabled, so no x264. MP4s are made
# with Apple's encoder instead.
# Usage: scripts/macos/ffmpeg.sh DIRECTORY
#   leaves ffmpeg, ffprobe, their licence and how they were built in DIRECTORY, and does nothing
#   when they are there already.
# Raise the version together with its checksum, from https://ffmpeg.org/releases/.
set -euo pipefail
version=9.1
sha256=1a4d394ae63d190a526cd052eb4415c156b5c5e2df37efab41a7de0b8fde2433
out=${1:?the directory to build into}
script=$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")" && pwd)/$(basename -- "${BASH_SOURCE[0]}")

# Every decoder and demuxer FFmpeg has of its own stays: people open videos from anywhere. What
# Turin writes is listed, which is what makes the programs small.
options=(
  --cc=clang --arch=arm64 --enable-pic
  --extra-cflags='-arch arm64 -mmacosx-version-min=15.0'
  --extra-ldflags='-arch arm64 -mmacosx-version-min=15.0'
  --disable-autodetect --enable-videotoolbox --enable-zlib
  --disable-doc --disable-ffplay --disable-debug --disable-network
  --disable-indevs --enable-indev=lavfi --disable-outdevs
  --disable-protocols --enable-protocol=file,pipe
  --disable-encoders
  --enable-encoder=aac,ffv1,gif,h264_videotoolbox,pcm_s16le,png,rawvideo,wrapped_avframe
  --disable-muxers --enable-muxer=gif,image2,ipod,matroska,mov,mp4,null,rawvideo,pcm_s16le,wav
  --disable-filters
  --enable-filter=aformat,alimiter,amix,anull,apad,aresample,asetpts,atrim,concat,copy,crop
  --enable-filter=format,fps,null,palettegen,paletteuse,pan,scale,setpts,split,tpad,trim
  # With lavfi above, what verify-bundle.sh makes its recording of.
  --enable-filter=sine,testsrc2
  --disable-bsfs --enable-bsf=aac_adtstoasc,extract_extradata,h264_mp4toannexb,hevc_mp4toannexb,setts,vp9_superframe_split
)

stamp="$version $sha256 $(shasum -a 256 "$script" | cut -d' ' -f1)"
if [[ -x $out/ffmpeg && -x $out/ffprobe && $(cat "$out/stamp" 2> /dev/null) == "$stamp" ]]; then
  exit 0
fi
work=$(mktemp -d)
trap 'rm -rf -- "$work"' EXIT
echo "==> Building FFmpeg $version"
curl -fsSL --retry 3 --connect-timeout 20 -o "$work/ffmpeg.tar.xz" \
  "https://ffmpeg.org/releases/ffmpeg-$version.tar.xz"
echo "$sha256  $work/ffmpeg.tar.xz" | shasum -a 256 -c - > /dev/null
tar -xJf "$work/ffmpeg.tar.xz" -C "$work"
cd "$work/ffmpeg-$version"
./configure "${options[@]}" > "$work/configure.log" || {
  tail -n 20 "$work/configure.log" ffbuild/config.log >&2
  exit 1
}
if ! grep -q '^#define CONFIG_GPL 0' config.h || ! grep -q '^#define CONFIG_NONFREE 0' config.h; then
  echo 'FFmpeg was configured with parts Turin may not ship.' >&2
  exit 1
fi
make -j "$(sysctl -n hw.ncpu)" ffmpeg ffprobe > "$work/make.log" 2>&1 || {
  tail -n 40 "$work/make.log" >&2
  exit 1
}
mkdir -p "$out"
strip ffmpeg ffprobe
cp ffmpeg ffprobe "$out/"
{
  echo "FFmpeg $version, unmodified, from https://ffmpeg.org/releases/ffmpeg-$version.tar.xz"
  echo "SHA-256 $sha256"
  echo "Built by Turin's scripts/macos/ffmpeg.sh with:"
  printf '  %s\n' "${options[@]}"
  echo
  cat COPYING.LGPLv2.1
} > "$out/FFmpeg-LICENSE"
echo "$stamp" > "$out/stamp"
