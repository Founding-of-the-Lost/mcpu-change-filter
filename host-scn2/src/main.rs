//! scn2: command-line host tool for the v38 1 GB experiment (SCN2 change filter over DDR3, fenced ring DMA).
//!
//!   scn2 info | smoke | verify FRAMES [permille=10] [every=100] [run=1] | bench PERMILLE [frames_ab=3] [frames_c=20] [run=1]
//! Card access lives in the library (src/lib.rs), shared with the MCPU Lab GUI.
use scn2_host::*;
use std::io;
use std::time::Instant;
fn info(c: &mut Card) -> io::Result<()> {
    let (bus, size, armed, cst, cops, setup, query) = c.dma_info()?;
    println!("driver: ring bus {bus:#x} size {size} (ring {} KiB) armed {armed} setup {setup:#x} query {query:#x}", c.ring >> 10);
    println!("card: 0x44c {cst:#x} ops {cops}");
    let st = c.s(0x04)?;
    println!("SCN2 status {st:#x}: busy {} en {} bme {} ring_idle {} ddr_ready {}", st & 1, st >> 1 & 1, st >> 2 & 1, st >> 3 & 1, st >> 4 & 1);
    let f = c.r32(0x4fc)?;
    println!("sys fence 0x4fc {f:#x}: quiet {} bridge_dead {} watchdog timeouts {} refused bursts {}", f >> 31, f >> 30 & 1, f >> 16 & 0xff, f & 0xffff);
    for (n, o) in [("frames", 0x1c), ("line writes", 0x20), ("lines sent", 0x24), ("groups sent", 0x28), ("clocks", 0x2c), ("anomalies", 0x30), ("wp", 0x54), ("rp", 0x50), ("ops", 0x58)] {
        println!("  {n:12} {}", c.s(o)?);
    }
    Ok(())
}

/// First-contact test, smallest possible DMA: fence cross-check, DMA-free producer run, then delta syncs of
/// 1 / 10 / 100 changed lines (a few hundred bytes up to ~10 KB of card-to-PC DMA). Stops at the first surprise.
fn smoke(c: &mut Card) -> io::Result<bool> {
    c.ready()?;
    c.adopt_ring()?;
    let (bus, _size, armed, _cst, _cops, _setup, _query) = c.dma_info()?;
    let (base, log2) = (c.s(0x40)?, c.s(0x44)?);
    println!("fence check: driver ring bus {bus:#x}, {} KiB, armed {armed} | card base {base:#x} log2 {log2}", c.ring >> 10);
    if bus >> 32 != 0 || base as u64 != bus || (1u32 << log2) != c.ring || !armed {
        println!("RESULT: FAIL (card fence does not match the driver's buffer - no DMA attempted)");
        return Ok(false);
    }
    let f0 = c.r32(0x4fc)?;
    let v0 = c.s(0x4c)? >> 16;
    println!("before: sys fence refusals {} watchdog {} | ring violations {v0}", f0 & 0xffff, f0 >> 16 & 0xff);
    // DMA-free: zero the tracking state, one frame with a single line write
    c.command(4)?;
    c.producer(1, 1, 0, 0x0bad_cafe)?;
    let w0 = c.s(0x20)?;
    c.command(1)?;
    let w = c.s(0x20)?.wrapping_sub(w0);
    println!("DMA-free frame: {w} line write(s) into DDR3 (expect 1)");
    if w != 1 {
        println!("RESULT: FAIL");
        return Ok(false);
    }
    let mut mirror = big();
    let mut ok = true;
    for (i, k) in [1u32, 10, 100].into_iter().enumerate() {
        if i > 0 {
            c.producer(k, 1, 0, 0x0bad_cafe ^ k)?;
            c.command(1)?;
        }
        let s = c.sync(2, &mut mirror)?; // includes END/ops and card-vs-ring line-count checks
        let f = c.r32(0x4fc)?;
        let v = c.s(0x4c)? >> 16;
        let fence_ok = f & 0xffff == f0 & 0xffff && v == v0 && f >> 30 & 1 == 0;
        println!("delta sync k={k:3}: {} lines in {} groups, {} ring bytes | refusals {} ring viol {v} bridge_dead {} -> {}",
                 s.lines, s.groups, s.bytes, f & 0xffff, f >> 30 & 1, if fence_ok && s.lines >= 1 && s.lines <= k as u64 { "ok" } else { "UNEXPECTED" });
        ok &= fence_ok && s.lines >= 1 && s.lines <= k as u64;
        if !ok {
            break;
        }
    }
    println!("RESULT: {}", if ok { "PASS" } else { "FAIL" });
    Ok(ok)
}

fn verify(c: &mut Card, frames: u32, permille: u32, every: u32, run: u32) -> io::Result<bool> {
    c.ready()?;
    c.adopt_ring()?;
    let k = ((LINES as u64 * permille as u64) / 1000).max(1) as u32; // total lines per frame (the card counts lines, not clumps)
    println!("verify: {frames} frames, {k} writes x run {run} per frame (~{permille}/1000 of lines), readback every {every}");
    let mut mirror = big();
    let mut check = big();
    c.command(4)?;
    let t0 = Instant::now();
    let s = c.sync(3, &mut mirror)?;
    println!("initial FULL: {} lines, {:.1} MB in {:.1} s", s.lines, s.bytes as f64 / 1e6, t0.elapsed().as_secs_f64());
    c.producer(k, run, 0, 0x1234_5678)?;
    let mut ok = true;
    let mut tot = 0u64;
    for f in 1..=frames {
        let mode = if f % 7 == 0 { 1 } else { 0 }; // mostly whole-line writes, some single 8-byte words
        c.sw(0x14, mode)?;
        c.command(1)?;
        let s = c.sync(2, &mut mirror)?;
        tot += s.lines;
        if f % every == 0 || f == frames {
            let t = Instant::now();
            c.sync(3, &mut check)?;
            let (bad, first) = diff_lines(&mirror, &check);
            println!("frame {f:5}: delta lines {:8}  readback {:.1} s: {}", s.lines, t.elapsed().as_secs_f64(),
                     if bad == 0 { "mirror == card".to_string() } else { format!("{bad} LINES DIFFER (first {first:?})") });
            ok &= bad == 0;
            if bad != 0 {
                break;
            }
        }
    }
    // negative control: one flipped byte in the mirror must be detected by the same comparison
    mirror[12345 * 64 + 7] ^= 0x40;
    let (bad, _) = diff_lines(&mirror, &check);
    println!("negative control (one byte flipped): {bad} line differs -> {}", if bad == 1 { "comparison works" } else { "COMPARISON BROKEN" });
    ok &= bad == 1;
    println!("RESULT: {} ({frames} frames, {tot} delta lines)", if ok { "PASS" } else { "FAIL" });
    Ok(ok)
}

struct M {
    wall: f64,
    cpu: f64,
    bytes: u64,
    lines: u64,
}

fn bench(c: &mut Card, permille: u32, fab: u32, fc: u32, run: u32) -> io::Result<()> {
    c.ready()?;
    c.adopt_ring()?;
    let k = ((LINES as u64 * permille as u64) / 1000).max(1) as u32; // total lines per frame (the card counts lines, not clumps)
    // per-run seed: streams from earlier runs are still in DDR3, replaying one would look like "no change"
    let seed = (0x9e37_79b9u32 ^ std::time::SystemTime::now().duration_since(std::time::UNIX_EPOCH).map(|d| d.subsec_nanos() ^ d.as_secs() as u32).unwrap_or(1)) | 1;
    println!("bench: {permille}/1000 -> {k} writes x run {run} per frame; A/B {fab} frames, C {fc} frames; ring {} KiB", c.ring >> 10);
    let mut cur = big();
    let mut prev = big();
    // A: full copy every frame
    c.producer(k, run, 0, seed)?;
    let mut a = M { wall: 0.0, cpu: 0.0, bytes: 0, lines: 0 };
    for _ in 0..fab {
        c.command(1)?;
        let (t, u) = (Instant::now(), cpu_s());
        let s = c.sync(3, &mut cur)?;
        a.wall += t.elapsed().as_secs_f64();
        a.cpu += cpu_s() - u;
        a.bytes += s.bytes;
    }
    // B: full copy + CPU diff against the previous copy. Fresh seed: replaying A's seed would rewrite data that is
    // already in memory, so the diff (and the "ideal" byte count derived from it) would see almost no change.
    c.sync(3, &mut prev)?;
    c.producer(k, run, 0, seed ^ 0x5555_5555)?;
    let mut b = M { wall: 0.0, cpu: 0.0, bytes: 0, lines: 0 };
    let mut ideal = 0u64;
    for _ in 0..fab {
        c.command(1)?;
        let (t, u) = (Instant::now(), cpu_s());
        let s = c.sync(3, &mut cur)?;
        let (n, _) = diff_lines(&cur, &prev);
        b.wall += t.elapsed().as_secs_f64();
        b.cpu += cpu_s() - u;
        b.bytes += s.bytes;
        b.lines += n;
        ideal += n;
        std::mem::swap(&mut cur, &mut prev);
    }
    // C: card deltas into a mirror (tracking cleared and mirror filled first, untimed)
    c.command(4)?;
    c.sync(3, &mut cur)?;
    c.producer(k, run, 0, seed ^ 0xaaaa_aaaa)?; // fresh seed again (see B)
    let mut cm = M { wall: 0.0, cpu: 0.0, bytes: 0, lines: 0 };
    for _ in 0..fc {
        c.command(1)?;
        let (t, u) = (Instant::now(), cpu_s());
        let s = c.sync(2, &mut cur)?;
        cm.wall += t.elapsed().as_secs_f64();
        cm.cpu += cpu_s() - u;
        cm.bytes += s.bytes;
        cm.lines += s.lines;
    }
    let (fa, fcf) = (fab as f64, fc as f64);
    let ideal_b = ideal as f64 * 64.0 / fa;
    println!("per frame          wall s     host CPU s     MB moved    lines");
    println!("A full copy     {:10.3} {:12.3} {:12.1}", a.wall / fa, a.cpu / fa, a.bytes as f64 / fa / 1e6);
    println!("B copy + diff   {:10.3} {:12.3} {:12.1} {:8.0} changed", b.wall / fa, b.cpu / fa, b.bytes as f64 / fa / 1e6, b.lines as f64 / fa);
    println!("C card deltas   {:10.3} {:12.3} {:12.2} {:8.0} sent", cm.wall / fcf, cm.cpu / fcf, cm.bytes as f64 / fcf / 1e6, cm.lines as f64 / fcf);
    println!("ideal (changed lines x 64 B)            {:12.2}", ideal_b / 1e6);
    println!("C vs B: wall {:.1}x  host CPU {:.1}x  bytes {:.2}x ideal",
             (b.wall / fa) / (cm.wall / fcf), (b.cpu / fa) / (cm.cpu / fcf).max(1e-9), (cm.bytes as f64 / fcf) / ideal_b.max(1.0));
    Ok(())
}

fn main() {
    let a: Vec<String> = std::env::args().collect();
    let n = |i: usize, d: u32| a.get(i).and_then(|s| s.parse().ok()).unwrap_or(d);
    let mut c = match Card::open() {
        Ok(c) => c,
        Err(e) => {
            eprintln!("open: {e}");
            std::process::exit(2);
        }
    };
    let r = match a.get(1).map(|s| s.as_str()) {
        Some("info") => info(&mut c).map(|_| true),
        Some("smoke") => smoke(&mut c),
        Some("verify") => verify(&mut c, n(2, 1000), n(3, 10), n(4, 100), n(5, 1)),
        Some("bench") => bench(&mut c, n(2, 10), n(3, 3), n(4, 20), n(5, 1)).map(|_| true),
        _ => {
            eprintln!("usage: scn2 info | smoke | verify FRAMES [permille] [every] [run] | bench PERMILLE [frames_ab] [frames_c] [run]");
            std::process::exit(1);
        }
    };
    match r {
        Ok(true) => {}
        Ok(false) => std::process::exit(5),
        Err(e) => {
            eprintln!("error: {e}");
            std::process::exit(3);
        }
    }
}

