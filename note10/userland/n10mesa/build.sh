#!/bin/sh
# R2a (GPU design 31.8): fetch Mesa 25.0.7, add the probe target, configure and build only the probe (and so only the
# libraries it links). usage: build.sh <work dir> <build name> [extra meson setup arguments]
set -eu
here=$(cd "$(dirname "$0")" && pwd)
work=$1 name=$2
shift 2
mkdir -p "$work"
cd "$work"
if [ ! -d mesa-25.0.7 ]; then
  curl -fsSLO https://archive.mesa3d.org/mesa-25.0.7.tar.xz
  echo '592272df3cf01e85e7db300c449df5061092574d099da275d19e97ef0510f8a6  mesa-25.0.7.tar.xz' > mesa.sha256
  if command -v sha256sum > /dev/null; then sha256sum -c mesa.sha256; else shasum -a 256 -c mesa.sha256; fi
  tar xf mesa-25.0.7.tar.xz
  cp "$here/n10mesa_probe.c" mesa-25.0.7/src/panfrost/
  # -Dtools=panfrost would also enter src/panfrost/tools, which needs libpanfrost_dep (not built without a driver)
  pm=mesa-25.0.7/src/panfrost/meson.build
  test "$(grep -c "^ *subdir('tools')\$" "$pm")" = 1
  grep -v "^ *subdir('tools')\$" "$pm" > "$pm.new"
  mv "$pm.new" "$pm"
  cat >> mesa-25.0.7/src/panfrost/meson.build <<'MESON'

executable(
  'n10mesa_probe',
  files('n10mesa_probe.c'),
  include_directories : [inc_include, inc_src, inc_panfrost],
  dependencies : [idep_nir, idep_mesautil],
  link_with : [libpanfrost_bifrost],
  c_args : [no_override_init_args],
  build_by_default : false,
)
MESON
fi
meson setup "$name" mesa-25.0.7 "$@" -Dbuildtype=debugoptimized -Dgallium-drivers= -Dvulkan-drivers= -Dplatforms= \
  -Degl=disabled -Dgbm=disabled -Dglx=disabled -Dopengl=false -Dgles1=disabled -Dgles2=disabled -Dllvm=disabled \
  -Dshader-cache=disabled -Dxmlconfig=disabled -Dexpat=disabled -Dzlib=disabled -Dzstd=disabled -Dlibunwind=disabled \
  -Dvalgrind=disabled -Dtools=panfrost
ninja -C "$name" src/panfrost/n10mesa_probe
