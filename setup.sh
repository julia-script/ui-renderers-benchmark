#!/usr/bin/env bash
# Fetches pinned framework sources and applies lightweight per-phase instrumentation patches.
set -euo pipefail
ROOT="$(cd "$(dirname "$0")" && pwd)"

echo "==> Generating shared 1000-message chat dataset..."
python3 "$ROOT/gen_chat.py"

# 1. SilkUI (use existing SILKUI=... env var or shallow-clone silk-lang/SilkUI)
if [[ -n "${SILKUI:-}" ]]; then
  SILKUI_DIR="$(cd "$SILKUI" && pwd)"
else
  SILKUI_DIR="$ROOT/silk/vendor/SilkUI"
  if [[ ! -d "$SILKUI_DIR/.git" ]]; then
    echo "==> Cloning silk-lang/SilkUI..."
    mkdir -p "$ROOT/silk/vendor"
    git clone --depth 1 https://github.com/silk-lang/SilkUI.git "$SILKUI_DIR"
  fi
fi
if ! grep -q 'ui_tree.text.shape' "$SILKUI_DIR/modules/tree/src/provider.silk"; then
  echo "==> Patching SilkUI provider.silk for text shaping spans..."
  git -C "$SILKUI_DIR" apply "$ROOT/patches/silk-provider-trace.patch"
fi
if ! git -C "$SILKUI_DIR" apply --reverse --check "$ROOT/patches/silk-window-timed.patch" 2>/dev/null; then
  echo "==> Patching SilkUI render thread for windowed GPU timing and memory phases..."
  if grep -q 'pub timed: bool' "$SILKUI_DIR/modules/tree/window/src/render_thread.silk"; then
    # Patched by an older revision of the patch: start those files over, only in the vendored checkout.
    if [[ "$SILKUI_DIR" == "$ROOT/silk/vendor/SilkUI" ]]; then
      git -C "$SILKUI_DIR" checkout -q -- $(git -C "$SILKUI_DIR" apply --numstat "$ROOT/patches/silk-window-timed.patch" | awk '{print $3}')
    else
      echo "SilkUI at $SILKUI_DIR has an older silk-window-timed.patch applied; revert it there first." >&2
      exit 1
    fi
  fi
  git -C "$SILKUI_DIR" apply "$ROOT/patches/silk-window-timed.patch"
fi
SILK_VER=$(grep -m1 -oh '"0\.1\.0-dev\.[^"]*"' "$SILKUI_DIR/silk.toml" | tr -d '"')
LIB_FONTS_REV=$(grep -m1 -oE 'lib-fonts\.git", rev = "[0-9a-f]{40}' "$SILKUI_DIR/modules/tree/silk.toml" | grep -oE '[0-9a-f]{40}')
sed -e "s#@SILKUI@#$SILKUI_DIR#g" \
    -e "s#@SILK_VERSION@#$SILK_VER#g" \
    -e "s#@LIB_FONTS@#$LIB_FONTS_REV#g" \
    "$ROOT/silk/silk.toml.in" > "$ROOT/silk/silk.toml"
ln -sfn "$ROOT/data" "$ROOT/silk/data"
ln -sfn "$ROOT/assets" "$ROOT/silk/assets"

# 2. Rune (anomalyco/rune pinned commit; uses Rune's built-in frame-profile feature)
RUNE_REV="${RUNE_REV:-d170ff6e4a9691e3db0b0ad83e7e719b720afc84}"
if [[ ! -d "$ROOT/rune/vendor/rune/.git" ]]; then
  echo "==> Fetching Rune ($RUNE_REV)..."
  mkdir -p "$ROOT/rune/vendor"
  git init -q "$ROOT/rune/vendor/rune"
  git -C "$ROOT/rune/vendor/rune" remote add origin https://github.com/anomalyco/rune.git
  git -C "$ROOT/rune/vendor/rune" fetch -q --depth 1 origin "$RUNE_REV"
  git -C "$ROOT/rune/vendor/rune" checkout -q FETCH_HEAD
fi
if ! git -C "$ROOT/rune/vendor/rune" apply --reverse --check "$ROOT/patches/rune.patch" 2>/dev/null; then
  echo "==> Patching Rune for the windowed harness (timed compositor, memory phases)..."
  # A checkout patched by an older revision of the patch starts over from the pinned sources.
  git -C "$ROOT/rune/vendor/rune" checkout -q -- crates/rune/src
  git -C "$ROOT/rune/vendor/rune" apply "$ROOT/patches/rune.patch"
fi

# 3. GPUI (zed-industries/zed v1.29.2 sparse checkout; zed-industries/gpui is currently README-only)
GPUI_REV="${GPUI_REV:-2de9e435a5d98657f35c260b5f4dd0979df659e6}"
if [[ ! -d "$ROOT/gpui/vendor/zed/crates/gpui" ]]; then
  echo "==> Fetching GPUI from zed-industries/zed ($GPUI_REV)..."
  mkdir -p "$ROOT/gpui/vendor"
  git init -q "$ROOT/gpui/vendor/zed"
  git -C "$ROOT/gpui/vendor/zed" remote add origin https://github.com/zed-industries/zed.git
  git -C "$ROOT/gpui/vendor/zed" config core.sparseCheckout true
  cat > "$ROOT/gpui/vendor/zed/.git/info/sparse-checkout" <<'LIST'
/Cargo.toml
/Cargo.lock
/LICENSE*
/crates/gpui*/
/crates/bench_metrics/
/crates/collections/
/crates/http_client/
/crates/refineable/
/crates/scheduler/
/crates/sum_tree/
/crates/ztracing/
/crates/ztracing_macro/
/crates/util/
/crates/util_macros/
/crates/perf/
/crates/media/
/crates/zlog/
/crates/reqwest_client/
LIST
  git -C "$ROOT/gpui/vendor/zed" fetch -q --depth 1 --filter=blob:none origin "$GPUI_REV"
  git -C "$ROOT/gpui/vendor/zed" checkout -q FETCH_HEAD
  # Apply instrumentation patch and remove .git so Cargo fingerprint ignores sparse excludes
  cp "$ROOT/patches/gpui_bench_prof.rs" "$ROOT/gpui/vendor/zed/crates/gpui/src/bench_prof.rs"
  git -C "$ROOT/gpui/vendor/zed" apply "$ROOT/patches/gpui.patch"
  rm -rf "$ROOT/gpui/vendor/zed/.git" "$ROOT/gpui/vendor/zed/.gitignore"
fi

# 4. FerroUI (0.5.0 from crates.io, vendor + patch ferroui-base)
if [[ ! -d "$ROOT/ferroui/vendor/ferroui-base" ]]; then
  echo "==> Fetching FerroUI 0.5.0 ferroui-base from crates.io..."
  mkdir -p "$ROOT/ferroui/vendor"
  curl -fsSL "https://crates.io/api/v1/crates/ferroui-base/0.5.0/download" -o /tmp/ferroui-base-0.5.0.crate
  tar -xzf /tmp/ferroui-base-0.5.0.crate -C "$ROOT/ferroui/vendor"
  mv "$ROOT/ferroui/vendor/ferroui-base-0.5.0" "$ROOT/ferroui/vendor/ferroui-base"
  rm -f /tmp/ferroui-base-0.5.0.crate
  patch -p1 -d "$ROOT/ferroui/vendor/ferroui-base" < "$ROOT/patches/ferroui-base.patch"
fi

# 5. NSH (longbridge/nsh pinned commit: AppKit + Core Animation + CoreText backend, Rust app)
NSH_REV="${NSH_REV:-3956890baf53fd880c374350cfa23d3a5d096c01}"
if [[ ! -d "$ROOT/nsh/vendor/nsh/.git" ]]; then
  echo "==> Fetching NSH ($NSH_REV)..."
  mkdir -p "$ROOT/nsh/vendor"
  git init -q "$ROOT/nsh/vendor/nsh"
  git -C "$ROOT/nsh/vendor/nsh" remote add origin https://github.com/longbridge/nsh.git
  git -C "$ROOT/nsh/vendor/nsh" fetch -q --depth 1 origin "$NSH_REV"
  git -C "$ROOT/nsh/vendor/nsh" checkout -q FETCH_HEAD
fi
if [[ ! -f "$ROOT/nsh/vendor/nsh/crates/nsh-core/src/bench_prof.rs" ]]; then
  echo "==> Patching NSH for per-phase timers..."
  git -C "$ROOT/nsh/vendor/nsh" apply "$ROOT/patches/nsh.patch"
fi

echo "==> Setup complete! Run ./build.sh next."
