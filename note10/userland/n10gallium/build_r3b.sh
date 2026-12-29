#!/bin/sh
# R3b (GPU design 54.6): n10r3b, the translator (n10air.c over the host's LLVM 14) and n10g.c over softpipe and the panfrost no-op shim.
# usage: build_r3b.sh <work dir>  ->  <work>/r3b/src/n10r3b
set -eu
here=$(cd "$(dirname "$0")" && pwd)
mkdir -p "$1"
cd "$1"
curl -fsSLO https://archive.mesa3d.org/mesa-25.0.7.tar.xz
echo '592272df3cf01e85e7db300c449df5061092574d099da275d19e97ef0510f8a6  mesa-25.0.7.tar.xz' | sha256sum -c -
tar xf mesa-25.0.7.tar.xz
mkdir mesa-25.0.7/src/n10
cp "$here/n10r3b.c" "$here/n10g.c" "$here/n10g.h" "$here/n10gallium_draw.c" "$here/../n10air/n10air.c" "$here/../n10air/n10air.h" \
   "$here/../n10bthelper/n10_gpu_caps.h" "$here/../n10bthelper/n10_gpu_abi.h" "$here/../n10bthelper/n10c_scenes.h" "$here/n10drm.h" mesa-25.0.7/src/n10/
python3 "$here/n10cbuf0.py" mesa-25.0.7            # v690 (gpu-port 101.1): the same Mesa change as the device build
sh "$here/../n10air/deriv.sh" mesa-25.0.7 mesa-25.0.7/src/n10/n10deriv.h
cat >> mesa-25.0.7/src/meson.build <<'MESON'

executable('n10r3b', files('n10/n10r3b.c', 'n10/n10g.c', 'n10/n10air.c'),
           include_directories : [inc_include, inc_src, inc_mapi, inc_mesa, inc_gallium, inc_gallium_aux, inc_panfrost],
           link_with : [libgallium, libsoftpipe, libws_null],
           dependencies : [driver_panfrost, idep_xmlconfig, idep_nir, idep_mesautil, dep_libdrm],
           c_args : ['-DN10_DEVICE', '-DN10_HOSTSW', no_override_init_args, '-isystem', '/usr/lib/llvm-14/include'],
           link_args : ['-L/usr/lib/llvm-14/lib', '-lLLVM-14', '-lm'],
           build_by_default : false)
MESON
meson setup r3b mesa-25.0.7 -Dbuildtype=debugoptimized -Dgallium-drivers=panfrost,softpipe -Dvulkan-drivers= -Dplatforms= \
  -Degl=disabled -Dgbm=disabled -Dglx=disabled -Dopengl=false -Dgles1=disabled -Dgles2=disabled -Dllvm=disabled -Dglvnd=disabled \
  -Dvideo-codecs= -Dshader-cache=disabled -Dxmlconfig=disabled -Dexpat=disabled -Dzlib=disabled -Dzstd=disabled \
  -Dlibunwind=disabled -Dvalgrind=disabled -Dtools=drm-shim
ninja -C r3b src/n10r3b src/panfrost/drm-shim/libpanfrost_noop_drm_shim.so
