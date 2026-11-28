# UI Renderers Per-Phase Benchmark

Per-phase profiling benchmark comparing six UI engines on the exact same **1,000-message simulated chat session** (1,500 richly formatted paragraphs with bold/italic/inline-code/links, 167 headings + 4-column data tables, 125 embedded PNG images with captions, 167 bullet lists, 100 code blocks, 125 blockquotes; 67,909 total words, ~45,760 UI nodes, unvirtualized):

- **SilkUI (raw `ui-tree`)** — direct `UiTree` without React/Loom, profiled via a custom zero-allocation ambient `Tracer` plus two `Prof.span` hooks around `TextMeasure.analyze`/`shape`.
- **Rune** (`anomalyco/rune`) — profiled via Rune's built-in `frame-profile` (`rune::take_frame_phases`).
- **GPUI** (`zed-industries/zed` `v1.29.2` `crates/gpui`; note that `zed-industries/gpui` currently only contains a placeholder README) — profiled via lightweight atomic counters (`gpui::bench_prof`) across `request_layout`, Taffy `compute_layout`, `LineLayoutCache`/cosmic-text shaping, `prepaint`, `paint`, and `scene.finish`.
- **FerroUI** (`0.5.0` + Skia) — profiled via lightweight atomic counters (`ferroui_base::bench_prof`) across `try_apply_styling`, `execute_initial_layout_pass`/`execute_layout_pass`, HarfBuzz `TextShaper::shape_text`, `CompositingRenderer::update_core`, and Skia `ServerCompositionTarget::render`.
- **NSH** (`longbridge/nsh` pinned commit, Rust app on the native macOS backend: one layer-backed `NSView` per node, CoreText, Core Animation) — profiled via per-thread timers added by `patches/nsh.patch` (`nsh_core::bench_prof`) around the engine thread's render, styles, CoreText typesetting, Taffy layout and diff, and the main thread's mount-item apply and Core Animation commit. Windowed only.
- **Chromium** (Google Chrome via `--trace-startup` + CDP) — separates everything before layout (browser init, renderer spawn/init, HTML/CSS parse, V8 compile/eval, DOM build, font load, style recalc) from HarfBuzz text shaping (`InlineNode::ShapeTextIncludingFirstLine`), pure LayoutNG, PrePaint/Paint/Commit, Skia raster, and compositor draw.

## Workloads

All five frameworks run the exact same three stages at `1040 x 720` (`scale = 1.0`) with bundled `Inter` (Regular/Bold/Italic), `JetBrains Mono`, and 4 PNG images:

1. **Initial Load** — cold setup through first complete rendered frame of all 1,000 messages.
2. **Scroll (`30 frames x 480 px`)** — sweeping 14,400 px through chat history (text, tables, images, code).
3. **Live Stream (`30 frames`)** — appending 6 words/frame to an active assistant reply pinned to the bottom, inserting a new paragraph at frame 10, a new user + rich assistant turn (with a table) at frame 15, and a streamed image at frame 22.

## Prerequisites

- **Rust** (stable toolchain) + `cargo`
- **Silk** (`silk` CLI + Clang 22 for release builds; see `silk-lang/silk`)
- **Node.js 22+** and **Python 3.10+**
- **Google Chrome** or **Chromium**
- On Linux: `libx11-dev libxkbcommon-dev libxkbcommon-x11-dev libxcb1-dev libwayland-dev wayland-protocols libfontconfig1-dev`

## Quick Start

```bash
# 1. Generate the shared 1,000-message chat dataset, fetch pinned frameworks, and apply profiling patches
#    (Optionally pass SILKUI=/path/to/local/SilkUI to reuse an existing checkout)
./setup.sh

# 2. Build all native release binaries (or pass a subset, e.g.: ./build.sh silk rune)
./build.sh

# 3. Run all benchmarks (3-run medians for native engines + Chromium trace)
python3 run_all.py

# On a machine with a hardware GPU, also test GPU-accelerated Chromium:
python3 run_all.py --gpu chromium

# Real windows + GPU rendering + presentation for every engine (takes over the screen):
python3 run_all.py --windowed --runs 5
# Memory runs: heap probe loaded + footprints (results/*-windowed-mem.json)
python3 run_all.py --windowed --memory --runs 3
python3 report.py     # results/report.html: per-phase stacked bars of the windowed runs (and memory, if present)
```

GPUI (zed v1.29.2) and NSH need a newer rustc than some stable toolchains; `gpui/rust-toolchain.toml` and `nsh/rust-toolchain.toml` pin 1.99.1 and `build.sh` builds from those directories.

## Output & Rendering Modes

`run_all.py` writes per-framework median JSON files to `results/` (gitignored) and prints side-by-side phase tables for Initial Load, Scroll, and Stream.

Note what the rendering phase measures in each harness:
- **FerroUI** and **Chromium** execute full Skia rasterization (CPU software rasterization by default, or GPU rasterization in Chromium with `--gpu`).
- **SilkUI** and **Rune** perform CPU glyph-mask/atlas rasterization while producing GPU scene/instance lists.
- **GPUI** (`HeadlessAppContext`) builds the full `Scene` without GPU shader execution.

### Windowed mode (`--windowed`)

The production path: each engine opens a real 1040 × 720 window at the display's native scale (2× on Retina), renders on the GPU and presents every frame with vsync on. Each frame waits for GPU completion before the next is driven, so phases are attributable. Results go to `results/<engine>-windowed.json` (native engines and Chromium: median of `--runs`).

| Engine | Window / GPU path | GPU time source |
|---|---|---|
| SilkUI | AppKit window, SilkUI render thread, Dawn on Metal, FIFO present | WebGPU timestamp queries |
| Rune | `rune::App` window, wgpu on Metal, `AutoVsync` | wgpu timestamp queries |
| GPUI | real `Application`, Metal renderer, `CAMetalDisplayLink` | `MTLCommandBuffer` GPU start/end |
| FerroUI | ferroui-desktop, Skia Graphite on Metal, CVDisplayLink render thread | `MTLCommandBuffer` GPU start/end (probe) |
| NSH | AppKit window, `AppView`, Core Animation layers composited by the WindowServer | not measured (out of process) |
| Chromium | headful `--app` window, GPU raster + compositing, vsync | not measured (CPU-side only) |

`report.py` compares the post-setup pipeline (tree build, styles, text shaping, layout, paint prep, raster/render prep, GPU encode, GPU execution) with an optional "Include setup" view of launch-to-first-frame.

### Memory (`--windowed --memory`)

Separate runs, since counting slows allocation down. `memprobe/libxbmem.dylib` (built by `./build.sh memprobe`) is loaded into the native engines with `DYLD_INSERT_LIBRARIES`: it interposes every malloc-family entry point (plain, zone, typed `malloc_type_*`, batch) and counts usable bytes per thread, outermost call only. Each harness reads the counters at its phase timers, so every `<phase>_ms` gets `<phase>_alloc_kb` (allocated during the phase, on its thread) and `<phase>_kept_kb` (not freed by its end); sections also record the heap and the physical footprint (`task_info`), and `first_frame_footprint_mb` / `first_frame_heap_kept_mb` give the non-heap growth (GPU buffers and textures, IOSurfaces). SilkUI maps large blocks itself and touches only part of them, so it also reports `<phase>_footprint_kb`, which the report uses for it.

Chromium can't load the probe. With `?mem=1` the page stops at each stage (page loaded → tree built detached → attached hidden with style + layout forced → shown → scrolled → streamed) while `run_chromium.mjs --memory` takes a memory-infra dump (renderer allocators: Oilpan objects, V8, PartitionAlloc, compositor tiles; GPU process: IOSurfaces, ANGLE/Dawn) and every Chrome process's footprint (`memprobe/build/pidmem`).
