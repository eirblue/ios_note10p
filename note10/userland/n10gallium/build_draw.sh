#!/bin/sh
# R2c: n10gallium_draw. usage: build_draw.sh <work dir> <mac|linux>
# mac:   build.sh's patched tree (libdrm stand-in) with the mock kernel -> <work>/mac/src/n10gallium_draw_mock
# linux: unpatched Mesa with the real libdrm, softpipe and the panfrost no-op shim -> <work>/linux/src/n10gallium_draw
set -eu
here=$(cd "$(dirname "$0")" && pwd)
work=$1 name=$2
if [ "$name" = mac ]; then
  sh "$here/build.sh" "$work" mac mock
  cd "$work"
else
  mkdir -p "$work"
  cd "$work"
  curl -fsSLO https://archive.mesa3d.org/mesa-25.0.7.tar.xz
  echo '592272df3cf01e85e7db300c449df5061092574d099da275d19e97ef0510f8a6  mesa-25.0.7.tar.xz' | sha256sum -c -
  tar xf mesa-25.0.7.tar.xz
  mkdir mesa-25.0.7/src/n10
fi
cp "$here/n10gallium_draw.c" "$here/../n10bthelper/n10_gpu_caps.h" mesa-25.0.7/src/n10/
if [ "$name" = mac ]; then
  # n10_args is build.sh's
  cat >> mesa-25.0.7/src/meson.build <<'MESON'

executable('n10gallium_draw_mock', files('n10/n10gallium_draw.c', 'n10/n10drm.c', 'n10/n10k_mock.c'),
           c_args : ['-DN10_STANDIN'], kwargs : n10_args)
MESON
  ninja -C mac src/n10gallium_draw_mock
else
  cat >> mesa-25.0.7/src/meson.build <<'MESON'

executable('n10gallium_draw', files('n10/n10gallium_draw.c'),
           include_directories : [inc_include, inc_src, inc_mapi, inc_mesa, inc_gallium, inc_gallium_aux, inc_panfrost],
           link_with : [libgallium, libsoftpipe, libws_null],
           dependencies : [driver_panfrost, idep_xmlconfig, idep_nir, idep_mesautil, dep_libdrm],
           build_by_default : false)
MESON
  meson setup linux mesa-25.0.7 -Dbuildtype=debugoptimized -Dgallium-drivers=panfrost,softpipe -Dvulkan-drivers= -Dplatforms= \
    -Degl=disabled -Dgbm=disabled -Dglx=disabled -Dopengl=false -Dgles1=disabled -Dgles2=disabled -Dllvm=disabled -Dglvnd=disabled \
    -Dvideo-codecs= -Dshader-cache=disabled -Dxmlconfig=disabled -Dexpat=disabled -Dzlib=disabled -Dzstd=disabled \
    -Dlibunwind=disabled -Dvalgrind=disabled -Dtools=drm-shim
  ninja -C linux src/n10gallium_draw src/panfrost/drm-shim/libpanfrost_noop_drm_shim.so
fi
