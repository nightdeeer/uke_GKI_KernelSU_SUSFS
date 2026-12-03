#!/bin/bash
# Integrate KernelPatch's LKM runtime into the GKI kernel tree as a builtin
# (CONFIG_KP_LKM=y) and wire SukiSU's KPM bridge onto __arm64_sys_truncate.
#
# Runs inside the CI workspace after KernelSU/SUSFS have been applied.
# Requires: KERNEL_ROOT, DEFCONFIG, GITHUB_WORKSPACE.
set -euo pipefail

KP_SRC="$GITHUB_WORKSPACE/KernelPatch"
KP_DIR="$KERNEL_ROOT/common/drivers/kernelpatch"
BRIDGE="$GITHUB_WORKSPACE/kp_sukisu_kpm.c"

echo "::group::clone KernelPatch"
rm -rf "$KP_SRC"
git clone --depth 1 https://github.com/bmax121/KernelPatch.git "$KP_SRC"
echo "::endgroup::"

mkdir -p "$KP_DIR"
rm -rf "$KP_DIR/kernel" "$KP_DIR/lkm"
cp -r "$KP_SRC/kernel" "$KP_DIR/kernel"
cp -r "$KP_SRC/lkm"    "$KP_DIR/lkm"
cp    "$KP_SRC/version" "$KP_DIR/version"
cp    "$BRIDGE"         "$KP_DIR/lkm/hook/sukisu_kpm.c"

# strip .transitN.text so _transit* stays in .text (survives free_initmem)
sed -i 's/__attribute__((section("\.transit[0-9]*\.text"))) //g' "$KP_DIR/kernel/base/hook.c"
if grep -q 'section("\.transit' "$KP_DIR/kernel/base/hook.c"; then echo "error: transit strip failed" >&2; exit 1; fi


# 1) register the new object in kernelpatch-objs
if ! grep -q "hook/sukisu_kpm.o" "$KP_DIR/lkm/Kbuild"; then
  sed -i 's|^\([[:space:]]*\)hook/hook_runtime\.o \\$|\1hook/hook_runtime.o \\\n\1hook/sukisu_kpm.o \\|' "$KP_DIR/lkm/Kbuild"
fi
grep -q "hook/sukisu_kpm.o" "$KP_DIR/lkm/Kbuild" || { echo "error: Kbuild patch failed" >&2; exit 1; }

# The adapter is a thin shim over KP internals; do not let a stray warning
# (macro redefinition, unused param, ...) abort the whole kernel build.
if ! grep -q "CFLAGS_hook/sukisu_kpm.o" "$KP_DIR/lkm/Kbuild"; then
  printf '\nCFLAGS_hook/sukisu_kpm.o += -Wno-error\n' >> "$KP_DIR/lkm/Kbuild"
fi

# 2) builtin 模式：KP 的全局符号会落进内核命名空间，与内核已有符号撞车。
#    module.c 定义了 struct kp_module modules;（内核也有 modules）
#    infra/sha256.c 定义了 sha256_init/update/final（内核 crypto 也有）
for f in $(grep -rl --include="*.c" --include="*.h" '\bmodules\b' "$KP_DIR/lkm" 2>/dev/null); do
  sed -i 's/\bmodules\b/kp_lkm_modules/g' "$f"
done
for sym in init update final; do
  for f in $(grep -rl --include="*.c" --include="*.h" "sha256_$sym" "$KP_DIR/lkm" 2>/dev/null); do
    sed -i "s/\bsha256_$sym\b/kp_sha256_$sym/g" "$f"
  done
done

# 3) declare the entry point next to the other kp_lkm prototypes
if ! grep -q "sukisu_kpm_hook_install" "$KP_DIR/lkm/include/kp_lkm.h"; then
  printf '\nint sukisu_kpm_hook_install(void);\n' >> "$KP_DIR/lkm/include/kp_lkm.h"
fi

# 3) patch init.c: drop KP's su hijack, install the SukiSU bridge
python3 - "$KP_DIR/lkm/core/init.c" <<'PY'
import sys
p = sys.argv[1]
s = open(p).read()

su_old = "\trc = kp_sucompat_hook_init();\n\tif (rc)\n\t\treturn rc;"
su_new = ("\t/* SukiSU owns /system/bin/su; KP's execve redirect would hijack it. */\n"
          "\tlogki(\"sucompat hook skipped (SukiSU provides su)\\n\");")
if su_old in s:
    s = s.replace(su_old, su_new)
elif "sucompat hook skipped" not in s:
    raise SystemExit("sucompat hook block not found in init.c")

sc_old = "\trc = kp_supercall_install();\n\tif (rc)\n\t\treturn rc;"
sc_new = (sc_old +
          "\n\n\t/* SukiSU KPM bridge (EL1h truncate protocol) */\n"
          "\trc = sukisu_kpm_hook_install();\n"
          "\tif (rc)\n"
          "\t\tlogkw(\"sukisu-kpm bridge install failed: %d\\n\", rc);")
if sc_old in s:
    s = s.replace(sc_old, sc_new)
elif "sukisu_kpm_hook_install" not in s:
    raise SystemExit("supercall install block not found in init.c")

open(p, "w").write(s)
print("init.c patched")
PY

# 4) wire Kconfig + Makefile at the top level of the kernel tree
if ! grep -q 'drivers/kernelpatch/lkm/Kconfig' "$KERNEL_ROOT/common/Kconfig"; then
  echo 'source "drivers/kernelpatch/lkm/Kconfig"' >> "$KERNEL_ROOT/common/Kconfig"
fi
if ! grep -q 'kernelpatch/lkm' "$KERNEL_ROOT/common/drivers/Makefile"; then
  echo 'obj-$(CONFIG_KP_LKM) += kernelpatch/lkm/' >> "$KERNEL_ROOT/common/drivers/Makefile"
fi

# 5) enable it in the defconfig that make will consume
sed -i '/CONFIG_KP_LKM/d' "$DEFCONFIG"
echo 'CONFIG_KP_LKM=y' >> "$DEFCONFIG"

echo "=== integration summary ==="
grep -n "sukisu_kpm" "$KP_DIR/lkm/Kbuild" || true
grep -n "sukisu_kpm_hook_install" "$KP_DIR/lkm/core/init.c" || true
grep -n "CONFIG_KP_LKM" "$DEFCONFIG" || true
echo "KernelPatch builtin integration ready"
