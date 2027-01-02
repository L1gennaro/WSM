#!/usr/bin/env bash
set -euo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
REIMS="$ROOT/upstream/reims-vgpu"
METAL="$ROOT/upstream/metal2vulkan-wsm"
QEMU="$REIMS/vendor/qemu"
PATCH="$ROOT/packaging/patches"

need_repo() {
  local dir="$1" expected="$2" label="$3"
  [[ -e "$dir/.git" ]] || { echo "Missing $label checkout: $dir" >&2; exit 2; }
  local actual
  actual="$(git -C "$dir" rev-parse HEAD)"
  [[ "$actual" == "$expected" ]] || {
    echo "$label revision mismatch: expected $expected, found $actual" >&2
    exit 3
  }
}

apply_patch() {
  local repo="$1" patch="$2"
  if git -C "$repo" apply --reverse --check "$patch" >/dev/null 2>&1; then
    echo "already applied: $(basename "$patch")"
    return
  fi
  if ! git -C "$repo" apply --check "$patch"; then
    echo "patch does not apply cleanly: $patch" >&2
    exit 4
  fi
  git -C "$repo" apply "$patch"
  echo "applied: $(basename "$patch")"
}

need_repo "$REIMS" "26fbaaa675014cdc7ba1ddc39b953fd1bbc42420" "reims-vgpu"
need_repo "$METAL" "2b45a18b5315fa8ef5f16dda3a90eba8834ba461" "metal2vulkan"
need_repo "$QEMU" "c143c2f437a0c6388bc90091aab8518624ec1b9f" "QEMU submodule"

apply_patch "$REIMS" "$PATCH/reims-vgpu-headless-mode.patch"
apply_patch "$REIMS" "$PATCH/reims-vgpu-use-patched-metal2vulkan.patch"
apply_patch "$REIMS" "$PATCH/reims-ctl-wsm.patch"
apply_patch "$METAL" "$PATCH/metal2vulkan-vk-incomplete.patch"

apply_patch "$QEMU" "$PATCH/qemu-whpx-wsm.patch"
apply_patch "$QEMU" "$PATCH/qemu-vnc-and-display-latency.patch"
apply_patch "$QEMU" "$PATCH/qemu-usb-kbd-1ms.patch"

PYTHON="$(command -v python3 || command -v python || true)"
[[ -n "$PYTHON" ]] || { echo "Python interpreter not found in MSYS2 PATH" >&2; exit 5; }
"$PYTHON" "$ROOT/scripts/patch-qemu-iphone-usb.py" "$QEMU"
git -C "$QEMU" diff --check
echo "WSM reims-vgpu and QEMU source preparation complete."
