#!/usr/bin/env bash
# Builds release binaries for SilkUI (raw ui-tree), Rune, GPUI, FerroUI, and NSH.
# Pass specific targets to build a subset: ./build.sh silk rune
set -euo pipefail
ROOT="$(cd "$(dirname "$0")" && pwd)"
TARGETS=("$@")
if [[ ${#TARGETS[@]} -eq 0 ]]; then
  TARGETS=(memprobe silk rune gpui ferroui nsh)
fi

for t in "${TARGETS[@]}"; do
  case "$t" in
    silk)
      echo "==> Building SilkUI (raw ui-tree)..."
      (cd "$ROOT/silk" && silk build --release --progress plain)
      ;;
    rune)
      echo "==> Building Rune..."
      cargo build --release --manifest-path "$ROOT/rune/Cargo.toml"
      ;;
    gpui)
      echo "==> Building GPUI..."
      (cd "$ROOT/gpui" && cargo build --release)  # rustc from gpui/rust-toolchain.toml
      ;;
    ferroui)
      echo "==> Building FerroUI..."
      cargo build --release --manifest-path "$ROOT/ferroui/Cargo.toml"
      ;;
    memprobe)
      echo "==> Building the memory probe (run_all.py --memory)..."
      mkdir -p "$ROOT/memprobe/build"
      clang -O2 -Wall -dynamiclib -o "$ROOT/memprobe/build/libxbmem.dylib" "$ROOT/memprobe/xbmem.c"
      clang -O2 -Wall -o "$ROOT/memprobe/build/pidmem" "$ROOT/memprobe/pidmem.c"
      ;;
    nsh)
      echo "==> Building NSH..."
      (cd "$ROOT/nsh" && cargo build --release)  # rustc from nsh/rust-toolchain.toml
      ;;
    *)
      echo "Unknown target: $t (expected: memprobe, silk, rune, gpui, ferroui, nsh)" >&2
      exit 1
      ;;
  esac
done

echo "==> Build complete! Run: python3 run_all.py"
