#!/bin/sh
# R3a (GPU design 44): Mesa 25.0.7's NIR and Bifrost compiler with n10air, Linux host with LLVM 14. usage: build.sh <work dir>
set -eu
here=$(cd "$(dirname "$0")" && pwd)
mkdir -p "$1"
cd "$1"
curl -fsSLO https://archive.mesa3d.org/mesa-25.0.7.tar.xz
echo '592272df3cf01e85e7db300c449df5061092574d099da275d19e97ef0510f8a6  mesa-25.0.7.tar.xz' | sha256sum -c -
tar xf mesa-25.0.7.tar.xz
cp "$here/n10air.c" "$here/n10air.h" "$here/../n10gallium/n10g.h" mesa-25.0.7/src/panfrost/
sh "$here/deriv.sh" mesa-25.0.7 mesa-25.0.7/src/panfrost/n10deriv.h
# -Dtools=panfrost would also enter src/panfrost/tools, which needs libpanfrost_dep (not built without a driver)
pm=mesa-25.0.7/src/panfrost/meson.build
test "$(grep -c "^ *subdir('tools')\$" "$pm")" = 1
grep -v "^ *subdir('tools')\$" "$pm" > "$pm.new"
mv "$pm.new" "$pm"
cat >> "$pm" <<'MESON'

executable(
  'n10air',
  files('n10air.c'),
  include_directories : [inc_include, inc_src, inc_panfrost],
  dependencies : [idep_nir, idep_mesautil],
  link_with : [libpanfrost_bifrost],
  c_args : [no_override_init_args, '-isystem', '/usr/lib/llvm-14/include'],
  link_args : ['-L/usr/lib/llvm-14/lib', '-lLLVM-14'],
  build_by_default : false,
)
MESON
meson setup b mesa-25.0.7 -Dbuildtype=debugoptimized -Dgallium-drivers= -Dvulkan-drivers= -Dplatforms= \
  -Degl=disabled -Dgbm=disabled -Dglx=disabled -Dopengl=false -Dgles1=disabled -Dgles2=disabled -Dllvm=disabled \
  -Dshader-cache=disabled -Dxmlconfig=disabled -Dexpat=disabled -Dzlib=disabled -Dzstd=disabled -Dlibunwind=disabled \
  -Dvalgrind=disabled -Dtools=panfrost
ninja -C b src/panfrost/n10air
