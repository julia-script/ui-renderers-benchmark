//! NSH (Native Shell, longbridge/nsh) on the shared chat workload, in its production macOS
//! path: a Rust app (no JS) in an `AppView` in a real on-screen NSWindow at the display's backing
//! scale. NSH renders natively: each node is an `NshView` (a layer-backed NSView), text is
//! typeset with CoreText on NSH's engine thread and drawn with CoreText into layers on the main
//! thread during Core Animation's commit; the WindowServer composites the layers (out of process,
//! on the GPU), so there is no in-process GPU encode or execution to time.
//!
//! Always windowed (`--windowed` is accepted and implied). The workload steps are sent to the app
//! as host events (`HostChannel::send`, the embedding API): the engine thread runs the app's
//! listener (state change, programmatic instant scroll), commits, and hands one batch at a time
//! to the main thread, which applies it to the views and commits Core Animation. A step counts
//! as done once the main thread applied everything the step caused and nothing else happened for
//! `QUIET` (NSH paces view creation over frames and mounts what a scroll uncovers in a second
//! batch, after the main thread reports the new offset), so each per-frame figure is the whole
//! of a step's work on both threads.
//!
//! Phase timers: `patches/nsh.patch` (`nsh_core::bench_prof`), exclusive per thread.

use std::cell::RefCell;
use std::rc::Rc;
use std::sync::Mutex;
use std::sync::atomic::Ordering::Relaxed;
use std::time::{Duration, Instant};

use chat_common::{
    Block, INITIAL_MESSAGES, INTER_BOLD, INTER_ITALIC, INTER_REGULAR, MONO, Mark, Message,
    SCROLL_FRAMES, SCROLL_STEP, STREAM_FRAMES, Span, apply_stream_step, colors as c,
    make_stream_message, mem, parse_corpus,
};
use nsh_core::bench_prof as prof;
use nsh_core::prelude::*;
use nsh_platform_macos::objc2::MainThreadMarker;
use nsh_platform_macos::objc2::MainThreadOnly;
use nsh_platform_macos::objc2_app_kit::{
    NSApplication, NSApplicationActivationPolicy, NSBackingStoreType, NSEventMask, NSScreen,
    NSWindow, NSWindowStyleMask,
};
use nsh_platform_macos::objc2_foundation::{NSDate, NSDefaultRunLoopMode, NSPoint, NSRect, NSRunLoop, NSSize, NSString};
use nsh_platform_macos::{App, AppOptions, AppView, Root};

const W: f64 = 1040.0;
const H: f64 = 720.0;
/// Nothing applied or computed for this long: the step's work is done (3 refreshes at 120 Hz).
const QUIET: Duration = Duration::from_millis(25);
const WATCHDOG: Duration = Duration::from_secs(180);

const SANS: &str = "Inter";
const MONO_FAMILY: &str = "JetBrains Mono";

/// Steps sent as host event "step": scroll i → i, prep → 1000, stream i → 2000 + i.
const PREP: u64 = 1000;
const STREAM: u64 = 2000;

static CORPUS: Mutex<Option<Vec<Message>>> = Mutex::new(None);

fn rgbc(hex: u32) -> Rgba {
    nsh_core::color::rgb(hex)
}

#[derive(Clone)]
struct Item(Rc<Message>);

impl PartialEq for Item {
    fn eq(&self, o: &Self) -> bool {
        Rc::ptr_eq(&self.0, &o.0)
    }
}

fn picture(i: usize) -> String {
    format!("{}/../assets/images/picture-{}.png", env!("CARGO_MANIFEST_DIR"), i % 4)
}

fn sans(t: Text, size: f32, weight: FontWeight, line: f32, color: u32) -> Text {
    t.font_family(SANS)
        .text_size(px(size))
        .font_weight(weight)
        .line_height(px(line))
        .text_color(rgbc(color))
}

fn inline(spans: &[Span], size: f32, line: f32, color: u32, italic: bool) -> Text {
    let mut t = sans(text(""), size, FontWeight::NORMAL, line, color);
    if italic {
        t = t.italic();
    }
    for s in spans {
        let span = text(s.text.clone());
        let span = match s.mark {
            Mark::None => span,
            Mark::Bold => span.font_weight(FontWeight::BOLD),
            Mark::Italic => span.italic(),
            Mark::Code => span.font_family(MONO_FAMILY).text_size(px(12.5)).bg(rgbc(c::TAG_BG)),
            Mark::Link => span.text_color(rgbc(c::LINK)),
        };
        t = t.child(span);
    }
    t
}

fn block(b: &Block) -> AnyElement {
    match b {
        Block::P(spans) => inline(spans, 14.0, 21.0, c::TEXT, false).into_element(),
        Block::Q(spans) => view()
            .pl(px(12.0))
            .border_l(px(3.0))
            .border_l_color(rgbc(c::QUOTE_LINE))
            .child(inline(spans, 14.0, 21.0, c::QUOTE_TEXT, true))
            .into_element(),
        Block::H(content) => sans(text(content.clone()), 16.0, FontWeight::BOLD, 22.0, c::HEADING).into_element(),
        Block::Ul(items) => view()
            .gap(px(4.0))
            .pl(px(4.0))
            .children(items.iter().map(|spans| {
                view()
                    .flex_row()
                    .gap(px(8.0))
                    .child(view().w(px(6.0)).h(px(6.0)).mt(px(8.0)).rounded(px(3.0)).bg(rgbc(c::MUTED)))
                    .child(inline(spans, 14.0, 20.0, c::TEXT, false).flex_1().min_w(px(0.0)))
            }))
            .into_element(),
        Block::Pre(lines) => view()
            .px(px(12.0))
            .py(px(10.0))
            .bg(rgbc(c::PRE_BG))
            .border_1()
            .border_color(rgbc(c::PRE_BORDER))
            .rounded(px(6.0))
            .children(lines.iter().map(|l| {
                text(l.clone())
                    .font_family(MONO_FAMILY)
                    .text_size(px(12.5))
                    .line_height(px(18.0))
                    .text_color(rgbc(c::PRE_TEXT))
            }))
            .into_element(),
        Block::Table { head, rows } => {
            let cell = |content: &str, column: usize, header: bool, odd: bool| {
                let t = sans(
                    text(content.to_owned()),
                    13.0,
                    if header { FontWeight::BOLD } else { FontWeight::NORMAL },
                    18.0,
                    if header { c::HEADING } else { c::TEXT },
                )
                .number_of_lines(1);
                let mut v = view()
                    .flex_1()
                    .min_w(px(0.0))
                    .px(px(8.0))
                    .py(px(5.0))
                    .border_b(px(1.0))
                    .border_b_color(rgbc(if header { c::CARD_BORDER } else { c::TD_BORDER }))
                    .child(t);
                if column == 0 {
                    v = v.flex_grow(2.0);
                }
                if header {
                    v = v.bg(rgbc(c::TH_BG));
                } else if odd {
                    v = v.bg(rgbc(c::TD_ODD));
                }
                v
            };
            let row = |cells: Vec<View>| view().flex_row().children(cells);
            view()
                .border_1()
                .border_color(rgbc(c::CARD_BORDER))
                .rounded(px(6.0))
                .overflow_hidden()
                .child(row(head.iter().enumerate().map(|(i, h)| cell(h, i, true, false)).collect()))
                .children(rows.iter().enumerate().map(|(r, rv)| {
                    row(rv.iter().enumerate().map(|(i, v)| cell(v, i, false, r % 2 == 1)).collect())
                }))
                .into_element()
        }
        Block::Img { picture: p, width, height, caption } => view()
            .gap(px(6.0))
            .items_start()
            .child(image(picture(*p)).w(px(*width)).h(px(*height)).rounded(px(8.0)))
            .child(sans(text(caption.clone()), 12.0, FontWeight::NORMAL, 16.0, c::MUTED))
            .into_element(),
    }
}

fn label(content: &str, size: f32, weight: FontWeight, line: f32, color: u32) -> Text {
    sans(text(content.to_owned()), size, weight, line, color)
}

fn msg_view(m: &Message) -> View {
    let av_bg = if m.mine { c::AVATAR_MINE } else { c::AVATAR_AI };
    let head = view()
        .flex_row()
        .items_center()
        .gap(px(10.0))
        .child(
            view()
                .w(px(30.0))
                .h(px(30.0))
                .rounded(px(15.0))
                .bg(rgbc(av_bg))
                .items_center()
                .justify_center()
                .child(label(&m.initials, 12.0, FontWeight::BOLD, 16.0, c::WHITE)),
        )
        .child(
            view()
                .child(label(&m.author, 14.0, FontWeight::BOLD, 18.0, c::AUTHOR))
                .child(label(&m.time, 12.0, FontWeight::NORMAL, 16.0, c::MUTED)),
        )
        .child(view().flex_1())
        .child(view().flex_row().gap(px(6.0)).children(m.tags.iter().map(|t| {
            view()
                .px(px(8.0))
                .py(px(2.0))
                .rounded(px(9.0))
                .bg(rgbc(c::TAG_BG))
                .child(label(t, 11.0, FontWeight::NORMAL, 14.0, c::TAG_TEXT))
        })));
    let (card_bg, card_border) =
        if m.mine { (c::MINE_CARD, c::MINE_BORDER) } else { (c::CARD, c::CARD_BORDER) };
    let mut card = view()
        .gap(px(10.0))
        .px(px(16.0))
        .py(px(14.0))
        .bg(rgbc(card_bg))
        .border_1()
        .border_color(rgbc(card_border))
        .rounded(px(10.0))
        .child(head)
        .children(m.blocks.iter().map(block));
    if !m.mine {
        let act = |s: &str| {
            view()
                .px(px(10.0))
                .py(px(3.0))
                .rounded(px(6.0))
                .bg(rgbc(c::ACT_BG))
                .child(label(s, 12.0, FontWeight::NORMAL, 16.0, c::TAG_TEXT))
        };
        card = card.child(view().flex_row().gap(px(8.0)).child(act("Copy")).child(act("Retry")).child(act("Cite")));
    }
    card
}

/// The app's state on the engine thread, beside its signal.
struct Model {
    extra: Vec<Message>,
    next_extra: usize,
    stream_id: usize,
}

thread_local! {
    static MODEL: RefCell<Option<Model>> = const { RefCell::new(None) };
}

#[component]
fn Chat() -> impl IntoElement {
    let all = CORPUS.lock().unwrap().take().expect("corpus");
    let extra = all[INITIAL_MESSAGES..].to_vec();
    let stream_id = all.len() + 1;
    let messages = signal(all[..INITIAL_MESSAGES].iter().cloned().map(|m| Item(Rc::new(m))).collect::<Vec<_>>());
    MODEL.with_borrow_mut(|m| *m = Some(Model { extra, next_extra: 0, stream_id }));
    let scroller = element_ref();
    on_host_event("step", move |data| {
        let step = data.as_u64().unwrap_or(0);
        if step < PREP {
            scroller.scroll_to(point(px(0.0), px((step as f32 + 1.0) * SCROLL_STEP)), false);
            return;
        }
        MODEL.with_borrow_mut(|model| {
            let model = model.as_mut().unwrap();
            let mut list = messages.get_untracked();
            if step == PREP {
                list.push(Item(Rc::new(make_stream_message(model.stream_id))));
            } else {
                // `apply_stream_step` changes the last message and may push new ones.
                let last = list.pop().unwrap();
                let mut tail = vec![(*last.0).clone()];
                apply_stream_step(
                    &mut tail,
                    &model.extra,
                    &mut model.next_extra,
                    (step - STREAM) as usize,
                    &mut model.stream_id,
                );
                list.extend(tail.into_iter().map(|m| Item(Rc::new(m))));
            }
            messages.set(list);
        });
        scroller.scroll_to_end(false);
    });
    view().size_full().bg(rgbc(c::BG)).child(
        scroll().element_ref(&scroller).flex_1().min_h(px(0.0)).child(
            view().gap(px(12.0)).px(px(24.0)).py(px(16.0)).child(each(
                move || messages.get(),
                |item: &Item| (item.0.id, item.0.version),
                |item, _| msg_view(&item.get_untracked().0),
            )),
        ),
    )
}

// ---- the driver (main thread) ---------------------------------------------------------------

fn ms(d: Duration) -> f64 {
    d.as_secs_f64() * 1000.0
}

fn pump(app: &NSApplication, for_: Duration) {
    let until = NSDate::dateWithTimeIntervalSinceNow(for_.as_secs_f64());
    // SAFETY: AppKit calls on the main thread.
    unsafe {
        while let Some(event) = app.nextEventMatchingMask_untilDate_inMode_dequeue(
            NSEventMask::Any,
            Some(&NSDate::distantPast()),
            NSDefaultRunLoopMode,
            true,
        ) {
            app.sendEvent(&event);
        }
        NSRunLoop::currentRunLoop().runMode_beforeDate(NSDefaultRunLoopMode, &until);
    }
}

/// A fingerprint of the pipeline's work for a change: the engine's phases and the batches the
/// main thread applied and committed. Display-link frames that commit no batch (the scroll
/// indicator fading out) do not count; their cost still lands in the step that is running.
fn activity() -> (u64, u64, u64) {
    let calls: u64 = prof::CALLS[..=prof::PREP].iter().map(|c| c.load(Relaxed)).sum();
    (calls, prof::BATCHES_APPLIED.load(Relaxed), prof::LAST_APPLIED_NS.load(Relaxed))
}

/// Pumps until something was applied after `start` and then nothing happened for `QUIET`.
fn settle(app: &NSApplication, batches_before: u64) {
    let start = Instant::now();
    let deadline = Instant::now() + WATCHDOG;
    let mut last = activity();
    let mut since = Instant::now();
    loop {
        pump(app, Duration::from_millis(2));
        let now = activity();
        if now != last {
            if std::env::var_os("XB_DEBUG").is_some() {
                let ph = prof::snapshot();
                eprintln!(
                    "  +{:7.2} ms calls {} batches {} [tree {:.2} style {:.2} text {:.2} layout {:.2} prep {:.2} apply {:.2} ca {:.2}]",
                    ms(start.elapsed()), now.0, now.1,
                    ph[0].ns as f64 / 1e6, ph[1].ns as f64 / 1e6, ph[2].ns as f64 / 1e6, ph[3].ns as f64 / 1e6,
                    ph[4].ns as f64 / 1e6, ph[5].ns as f64 / 1e6, ph[6].ns as f64 / 1e6
                );
            }
            last = now;
            since = Instant::now();
        } else if now.1 > batches_before && since.elapsed() >= QUIET {
            return;
        }
        if Instant::now() > deadline {
            eprintln!("nsh: watchdog: the window never settled");
            std::process::exit(2);
        }
    }
}

#[derive(Clone, Copy, Default)]
struct Snap {
    phases: [prof::Phase; prof::N],
    batches: u64,
    last_ns: u64,
}

fn snap() -> Snap {
    Snap {
        phases: prof::snapshot(),
        batches: prof::BATCHES_APPLIED.load(Relaxed),
        last_ns: prof::LAST_APPLIED_NS.load(Relaxed),
    }
}

/// (key, phase, thread) as reported.
const KEYS: &[(&str, usize, &str)] = &[
    ("tree_build", prof::TREE, "engine"),
    ("style", prof::STYLE, "engine"),
    ("text_shape", prof::TEXT, "engine"),
    ("layout_pure", prof::LAYOUT, "engine"),
    ("paint_prep", prof::PREP, "engine"),
    ("apply", prof::APPLY, "main"),
    ("ca_commit", prof::CA_COMMIT, "main"),
    ("text_main", prof::TEXT_MAIN, "main"),
];

struct Section {
    /// Phase deltas over the section.
    d: [prof::Phase; prof::N],
    frames: usize,
    batches: u64,
    /// Summed step wall time: step sent → its last Core Animation commit ended.
    wall_ms: f64,
    /// Heap and footprint when the section ended (memory runs).
    totals: Option<String>,
}

fn section(a: &Snap, b: &Snap, frames: usize, wall_ms: f64, totals: Option<String>) -> Section {
    let d = std::array::from_fn(|i| prof::Phase {
        ns: b.phases[i].ns - a.phases[i].ns,
        alloc: b.phases[i].alloc - a.phases[i].alloc,
        kept: b.phases[i].kept - a.phases[i].kept,
        calls: b.phases[i].calls - a.phases[i].calls,
    });
    Section { d, frames, batches: b.batches - a.batches, wall_ms, totals }
}

fn emit(out: &mut String, s: &Section, update: bool, extra: &[(&str, f64)]) {
    let n = s.frames.max(1) as f64;
    let mut kv: Vec<(String, f64)> = Vec::new();
    let memory = mem::enabled();
    for &(key, p, _) in KEYS {
        let key = if update && key == "tree_build" { "update" } else { key };
        kv.push((format!("{key}_ms"), s.d[p].ns as f64 / 1e6 / n));
        if memory {
            kv.push((format!("{key}_alloc_kb"), s.d[p].alloc as f64 / 1024.0 / n));
            kv.push((format!("{key}_kept_kb"), s.d[p].kept as f64 / 1024.0 / n));
        }
    }
    let engine: f64 = [prof::TREE, prof::STYLE, prof::TEXT, prof::LAYOUT, prof::PREP].iter().map(|&p| s.d[p].ns as f64).sum::<f64>() / 1e6 / n;
    let main: f64 = [prof::APPLY, prof::CA_COMMIT, prof::TEXT_MAIN].iter().map(|&p| s.d[p].ns as f64).sum::<f64>() / 1e6 / n;
    kv.push(("text_shape_calls".into(), s.d[prof::TEXT].calls as f64 / n));
    kv.push(("engine_thread_ms".into(), engine));
    kv.push(("main_thread_ms".into(), main));
    kv.push(("cpu_build_ms".into(), engine + main));
    kv.push(("batches".into(), s.batches as f64 / n));
    if s.frames > 1 {
        kv.push(("frames".into(), s.frames as f64));
    }
    kv.push(("frame_total_ms".into(), s.wall_ms / n));
    for (k, v) in extra {
        kv.push(((*k).into(), *v));
    }
    out.push_str("{\n");
    for (k, v) in &kv {
        out.push_str(&format!("    \"{k}\": {v:.4},\n"));
    }
    match &s.totals {
        Some(t) => out.push_str(&format!("    {t}\n")),
        None => {
            out.pop();
            out.pop();
            out.push('\n');
        }
    }
    out.push_str("  }");
}

fn main() {
    let t_start = Instant::now();
    let _ = prof::epoch();
    let m0 = mem::Mark::now();
    let all = parse_corpus();
    let corpus_parse_ms = ms(t_start.elapsed());
    let corpus_mem = m0.since();
    *CORPUS.lock().unwrap() = Some(all);

    let t_rt = Instant::now();
    let m_rt = mem::Mark::now();
    let mtm = MainThreadMarker::new().expect("main thread");
    let app = NSApplication::sharedApplication(mtm);
    app.setActivationPolicy(NSApplicationActivationPolicy::Regular);
    // SAFETY: AppKit calls on the main thread.
    app.finishLaunching();
    let screen = NSScreen::mainScreen(mtm).expect("a screen");
    let frame = screen.frame();
    let content = NSRect::new(NSPoint::new(80.0, frame.size.height - 80.0 - 32.0 - H), NSSize::new(W, H));
    // SAFETY: a plain titled window, made on the main thread and kept until exit.
    let window = unsafe {
        NSWindow::initWithContentRect_styleMask_backing_defer(
            NSWindow::alloc(mtm),
            content,
            NSWindowStyleMask::Titled | NSWindowStyleMask::Closable,
            NSBackingStoreType::Buffered,
            false,
        )
    };
    unsafe { window.setReleasedWhenClosed(false) };
    window.setTitle(&NSString::from_str("NSH chat benchmark"));
    let view = AppView::new(mtm, AppOptions { size: (W as i32, H as i32), ..AppOptions::default() });
    window.setContentView(Some(&view.view()));
    window.makeKeyAndOrderFront(None);
    #[allow(deprecated)]
    app.activateIgnoringOtherApps(true);
    pump(&app, Duration::from_millis(1));
    let runtime_setup_ms = ms(t_rt.elapsed());
    let rt_mem = m_rt.since();

    // Initial: the engine starts, mounts the app (1,000 messages; NSH culls what is out of the
    // scroll view's sight) and the main thread makes the views.
    let root = Root::of::<Chat>().font(INTER_REGULAR).font(INTER_BOLD).font(INTER_ITALIC).font(MONO);
    let pre = mem::read();
    let s0 = snap();
    let t_load = Instant::now();
    view.load(App::Rust(root));
    settle(&app, 0);
    let s1 = snap();
    let initial_wall = ms(Duration::from_nanos(s1.last_ns) .saturating_sub(t_load.duration_since(prof::epoch())));
    let cold_total_ms = ms(Duration::from_nanos(s1.last_ns).saturating_sub(t_start.duration_since(prof::epoch())));
    let post = mem::read();
    let after_initial = mem::totals_json();
    mem::reset_peak();

    let host = view.host();
    let run = |step: u64| -> f64 {
        let before = prof::BATCHES_APPLIED.load(Relaxed);
        let sent = prof::now_ns();
        host.send("step", nsh_core::JsonValue::from(step)).expect("host event");
        settle(&app, before);
        (prof::LAST_APPLIED_NS.load(Relaxed).saturating_sub(sent)) as f64 / 1e6
    };

    let s2 = snap();
    let mut scroll_wall = 0.0;
    for i in 0..SCROLL_FRAMES {
        scroll_wall += run(i as u64);
    }
    let s3 = snap();
    let after_scroll = mem::totals_json();
    mem::reset_peak();
    run(PREP);
    let s4 = snap();
    let mut stream_wall = 0.0;
    for i in 0..STREAM_FRAMES {
        stream_wall += run(STREAM + i as u64);
    }
    let s5 = snap();
    let after_stream = mem::totals_json();

    if let Ok(path) = std::env::var("XB_SCREENSHOT") {
        let _ = std::process::Command::new("screencapture")
            .args(["-x", "-l", &window.windowNumber().to_string(), &path])
            .status();
    }
    if let Ok(hold) = std::env::var("XB_HOLD_MS") {
        let until = Instant::now() + Duration::from_millis(hold.parse().unwrap_or(0));
        while Instant::now() < until {
            pump(&app, Duration::from_millis(5));
        }
    }

    let scale = window.backingScaleFactor();
    let refresh = screen.maximumFramesPerSecond();
    let initial = section(&s0, &s1, 1, initial_wall, after_initial);
    let scroll = section(&s2, &s3, SCROLL_FRAMES, scroll_wall, after_scroll);
    let stream = section(&s4, &s5, STREAM_FRAMES, stream_wall, after_stream);
    let _ = s4;

    let mut o = String::new();
    o.push_str("{\n  \"framework\": \"NSH\",\n");
    o.push_str(&format!("  \"messages\": {INITIAL_MESSAGES},\n  \"runs\": 1,\n  \"machine\": \"Darwin arm64\",\n"));
    o.push_str("  \"initial\": ");
    let mut extra = vec![
        ("corpus_parse_ms", corpus_parse_ms),
        ("runtime_setup_ms", runtime_setup_ms),
        ("cold_total_ms", cold_total_ms),
    ];
    if mem::enabled() {
        extra.push(("corpus_parse_alloc_kb", corpus_mem.alloc_kb()));
        extra.push(("corpus_parse_kept_kb", corpus_mem.kept_kb()));
        extra.push(("runtime_setup_alloc_kb", rt_mem.alloc_kb()));
        extra.push(("runtime_setup_kept_kb", rt_mem.kept_kb()));
    }
    if let (Some(a), Some(b)) = (pre, post) {
        // Process-wide over the first frame (both threads): footprint growth and heap kept.
        extra.push(("first_frame_footprint_mb", (b.footprint as f64 - a.footprint as f64) / 1048576.0));
        extra.push(("first_frame_heap_kept_mb", (b.live - a.live) as f64 / 1048576.0));
        extra.push(("setup_footprint_mb", a.footprint as f64 / 1048576.0));
    }
    emit(&mut o, &initial, false, &extra);
    o.push_str(",\n  \"scroll_per_frame\": ");
    emit(&mut o, &scroll, true, &[]);
    o.push_str(",\n  \"stream_per_frame\": ");
    emit(&mut o, &stream, true, &[]);
    o.push_str(",\n  \"windowed\": true,\n");
    o.push_str(&format!("  \"scale\": {scale:.1},\n  \"surface_px\": [{}, {}],\n", (W * scale) as u32, (H * scale) as u32));
    o.push_str(&format!("  \"refresh_hz\": {refresh:.1},\n"));
    o.push_str("  \"gpu_backend\": \"Core Animation (layers composited by the WindowServer on the GPU, out of process)\",\n");
    o.push_str("  \"gpu_exec_source\": \"none: compositing happens in the WindowServer; no in-process GPU work to time\",\n");
    o.push_str("  \"threads\": {\"tree_build\": \"engine\", \"update\": \"engine\", \"style\": \"engine\", \"text_shape\": \"engine\", \"layout_pure\": \"engine\", \"paint_prep\": \"engine\", \"apply\": \"main\", \"ca_commit\": \"main\", \"text_main\": \"main\"},\n");
    o.push_str("  \"phase_notes\": {\"tree_build\": \"app code + component rendering (engine thread commit)\", \"paint_prep\": \"post-layout commit work: culling, lists, text and view mount items (the diff)\", \"apply\": \"mount items applied to NSViews/CALayers\", \"ca_commit\": \"Core Animation commit: layout, layer drawing (CoreText CPU raster) and encoding to the render server\"},\n");
    o.push_str(&format!("  \"process_wall_ms\": {:.2}\n}}\n", ms(t_start.elapsed())));
    print!("{o}");
    view.stop();
    window.close();
}
