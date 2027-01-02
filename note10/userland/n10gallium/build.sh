#!/bin/sh
# R2b (GPU design 35.2 / 42): Mesa 25.0.7 with the panfrost gallium driver over our libdrm stand-in.
# usage: build.sh <work dir> <build name> <mock|probe|lib> [extra meson setup arguments]
# lib (v676): the objects of n10mesa.dylib (R2b's probe, the gallium interface n10g.c and the AIR translator), darwin only.
# mock: host build whose kernel is memory (n10k_mock.c); probe: the device's IOKit transport (n10k_iokit.c).
set -eu
here=$(cd "$(dirname "$0")" && pwd)
work=$1 name=$2 kind=$3
shift 3
mkdir -p "$work"
cd "$work"
if [ ! -d mesa-25.0.7 ]; then
  curl -fsSLO https://archive.mesa3d.org/mesa-25.0.7.tar.xz
  echo '592272df3cf01e85e7db300c449df5061092574d099da275d19e97ef0510f8a6  mesa-25.0.7.tar.xz' > mesa.sha256
  if command -v sha256sum > /dev/null; then sha256sum -c mesa.sha256; else shasum -a 256 -c mesa.sha256; fi
  tar xf mesa-25.0.7.tar.xz
  cp "$here/xf86drm.h" "$here/n10drm.h" mesa-25.0.7/include/
  mkdir mesa-25.0.7/src/n10
  cp "$here/n10drm.c" "$here/n10k.h" "$here/n10k_iokit.c" "$here/n10k_mock.c" "$here/n10gallium_probe.c" "$here/n10drmtest.c" "$here/n10surftest.c" \
     "$here/n10r3b.c" "$here/../n10bthelper/n10c_scenes.h" "$here/../n10bthelper/n10_gpu_abi.h" mesa-25.0.7/src/n10/
  cp "$here/n10g.c" "$here/n10g.h" "$here/n10llvm.h" "$here/n10gallium_draw.c" "$here/../n10bthelper/n10_gpu_caps.h" \
     "$here/../n10air/n10air.c" "$here/../n10air/n10air.h" "$here/../n10mesa/n10mesa_probe.c" mesa-25.0.7/src/n10/
  sh "$here/../n10air/deriv.sh" mesa-25.0.7 mesa-25.0.7/src/n10/n10deriv.h
  # the three changes of GPU design 42: map, unmap, tiler heap of 16 MiB (N10_BO_MAX); each must match exactly once
  python3 - <<'PY'
for path, old, new in (
    ('src/panfrost/lib/kmod/pan_kmod.h', 'os_mmap(', 'n10_drm_mmap('),
    # v679 (GPU design 58.5): the size of an imported surface; the declaration goes where the function is first used
    ('src/panfrost/lib/kmod/pan_kmod.c', 'size_t size = lseek(fd, 0, SEEK_END);', 'size_t size = n10_drm_lseek(fd, 0, SEEK_END);'),
    ('src/gallium/drivers/panfrost/pan_bo.c', 'os_munmap(', 'n10_drm_unmap('),
    ('src/gallium/drivers/panfrost/pan_device.c', '128 * 1024 * 1024, PAN_BO_INVISIBLE', '16 * 1024 * 1024, PAN_BO_INVISIBLE'),
):
    path = 'mesa-25.0.7/' + path
    text = open(path).read()
    assert text.count(old) == 1, (path, old, text.count(old))
    text = text.replace(old, new)
    if path.endswith('pan_kmod.c'):
        text = '#include "n10drm.h"\n' + text
    open(path, 'w').write(text)
PY
  # v689 (gpu-port 97.1): count the shader compiles at a draw (n10drm.c); the definition must be found exactly once
  python3 - <<'PY'
import glob, re
found = []
for path in sorted(glob.glob('mesa-25.0.7/src/gallium/drivers/panfrost/*.c')):
    text = open(path).read()
    found += [(path, text, m) for m in re.finditer(r'\bpanfrost_shader_get\([^;{}()]*\)\s*\{\n', text)]
assert len(found) == 1, [f[0] for f in found]
path, text, m = found[0]
text = (text[:m.end()] + '   unsigned long long n10_c __attribute__((cleanup(n10_comp_end))) = n10_comp_begin();\n' + text[m.end():])
text = '#include "n10drm.h"\n' + text
open(path, 'w').write(text)
PY
  # v690 (gpu-port 101.1): constant block 0 from a real buffer
  python3 "$here/n10cbuf0.py" mesa-25.0.7
  # v691 (gpu-port 105.1): Mesa keeps its pool buffers, and only those
  python3 "$here/n10bocache.py" mesa-25.0.7
  # v728 (gpu-port 262 item 1b): a discarded texture buffer is taken again in turn
  python3 "$here/n10spare.py" mesa-25.0.7
  cat >> mesa-25.0.7/src/meson.build <<'MESON'

n10_args = {
  'include_directories' : [inc_include, inc_src, inc_mapi, inc_mesa, inc_gallium, inc_gallium_aux, inc_panfrost],
  'link_with' : [libgallium],
  'dependencies' : [driver_panfrost, idep_xmlconfig, idep_nir, idep_mesautil],
  'build_by_default' : false,
}
executable('n10gallium_mock', files('n10/n10gallium_probe.c', 'n10/n10drm.c', 'n10/n10k_mock.c'), kwargs : n10_args)
# v679 (GPU design 58.7): the stand-in alone over the mock kernel
executable('n10gallium_drmtest', files('n10/n10drmtest.c', 'n10/n10drm.c', 'n10/n10k_mock.c'), kwargs : n10_args)
if host_machine.system() == 'darwin'
  executable('n10gallium_probe', files('n10/n10gallium_probe.c', 'n10/n10drm.c', 'n10/n10k_iokit.c'),
             link_args : ['-framework', 'IOKit', '-framework', 'CoreFoundation'], kwargs : n10_args)
  # v681: surface textures over the mock kernel
  executable('n10gallium_surftest', files('n10/n10surftest.c', 'n10/n10g.c', 'n10/n10air.c', 'n10/n10drm.c', 'n10/n10k_mock.c'),
             c_args : ['-DN10_DEVICE', no_override_init_args], kwargs : n10_args)
  # v690 (gpu-port 101.3): the C scenes through the panfrost driver over the mock kernel (no pixel check)
  executable('n10gallium_scenes', files('n10/n10r3b.c', 'n10/n10g.c', 'n10/n10air.c', 'n10/n10drm.c', 'n10/n10k_mock.c'),
             c_args : ['-DN10_DEVICE', '-DN10_SCENES', no_override_init_args], kwargs : n10_args)
  # v676: built only for its objects (the workflow links them into the dylib); n10mesa_probe.c has the main
  executable('n10gallium_lib', files('n10/n10g.c', 'n10/n10air.c', 'n10/n10mesa_probe.c', 'n10/n10drm.c', 'n10/n10k_iokit.c'),
             c_args : ['-DN10_DEVICE', no_override_init_args],
             link_args : ['-framework', 'IOKit', '-framework', 'CoreFoundation'], kwargs : n10_args)
endif
MESON
fi
meson setup "$name" mesa-25.0.7 "$@" -Dbuildtype=debugoptimized -Dgallium-drivers=panfrost -Dvulkan-drivers= -Dplatforms= \
  -Degl=disabled -Dgbm=disabled -Dglx=disabled -Dopengl=false -Dgles1=disabled -Dgles2=disabled -Dllvm=disabled -Dglvnd=disabled \
  -Dvideo-codecs= -Dshader-cache=disabled -Dxmlconfig=disabled -Dexpat=disabled -Dzlib=disabled -Dzstd=disabled \
  -Dlibunwind=disabled -Dvalgrind=disabled -Dtools=
ninja -C "$name" "src/n10gallium_$kind"
if [ "$kind" = mock ]; then
  ninja -C "$name" src/n10gallium_surftest src/n10gallium_drmtest
  if [ "$(uname)" = Darwin ]; then ninja -C "$name" src/n10gallium_scenes; fi
fi
