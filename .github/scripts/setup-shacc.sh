#!/usr/bin/env bash
set -euo pipefail

cd "$RUNNER_TEMP"
download() {
  curl -fsSL --retry 3 -o "$1" "$2"
  echo "$3  $1" | sha256sum --check
}

download shacc.zip \
  https://github.com/shoui520/Vita3K-Shacc/releases/download/release/Vita3K-Shacc-linux-x86_64.zip \
  41e33c1ab777783fd23b5d5008ce96a0b68c54655d6fa830ff3ef8bfd5ae6b81
download libshacccg.suprx \
  https://github.com/AnimMouse/SceShaccCg/raw/refs/heads/main/libshacccg.suprx \
  188adb8c34c3983d63244c32d981fd7b518a8dcfd200f5886233fface6b5fa40
# The release ZIP lacks upstream's installer, which verifies all three 3.74 PUPs.
download setup-shacc.py \
  https://raw.githubusercontent.com/shoui520/Vita3K-Shacc/f8cac9a0af8100d313cb4b86285fb75dcb46235e/tools/shacc-host/setup-shacc.py \
  10d750fdb5a928b28447bb8ab9b0cd3d78e779528d8af0ab59e354ee477a8ae1
unzip -q shacc.zip
bundle="$PWD/Vita3K-Shacc-linux-x86_64"
python3 setup-shacc.py --root "$PWD/shacc-root" --libshacccg libshacccg.suprx \
  --host "$bundle/vita3k-shacc" --service-vpk "$bundle/vita3k-shacc-service.vpk"

# Each concurrent compiler locks its own Vita filesystem.
configs="$PWD/shacc-root/shacc.conf"
for i in 2 3 4; do
  root="$PWD/shacc-root-$i"
  cp -a shacc-root "$root"
  sed -i "s|^root=.*|root=$root|" "$root/shacc.conf"
  configs+=";$root/shacc.conf"
done
echo "GE_SHACC_CONFIG=$configs" >> "$GITHUB_ENV"
