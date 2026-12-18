//! Host-only baseline for the M3 change filter: the same 1 GB "find what changed" job, but with the data already in
//! host RAM (DDR5). Same size as the card (16,252,928 lines x 64 B), same kind of update (random whole-line writes with
//! fresh data), same output (the mirror brought up to date, changed-line count). The writes ("producer") are untimed,
//! like on the card. usage: ddr5-bench [frames=5] [threads=0 -> all]
use std::time::Instant;

const LINES: usize = 16_252_928;
const LINE: usize = 64;

fn xs(s: &mut u64) -> u64 { *s ^= *s << 13; *s ^= *s >> 7; *s ^= *s << 17; *s }

/// Compare cur against mirror line by line; copy changed lines into mirror; return the count.
fn diff_sync(cur: &[u8], mirror: &mut [u8], threads: usize) -> u64 {
    let per = (LINES + threads - 1) / threads * LINE;
    std::thread::scope(|sc| {
        let hs: Vec<_> = cur.chunks(per).zip(mirror.chunks_mut(per)).map(|(c, m)| sc.spawn(move || {
            let mut n = 0u64;
            for (cl, ml) in c.chunks_exact(LINE).zip(m.chunks_exact_mut(LINE)) {
                if cl != ml { ml.copy_from_slice(cl); n += 1; }
            }
            n
        })).collect();
        hs.into_iter().map(|h| h.join().unwrap()).sum()
    })
}

fn copy_all(src: &[u8], dst: &mut [u8], threads: usize) {
    let per = (LINES + threads - 1) / threads * LINE;
    std::thread::scope(|sc| {
        for (s, d) in src.chunks(per).zip(dst.chunks_mut(per)) { sc.spawn(move || d.copy_from_slice(s)); }
    });
}

fn main() {
    let a: Vec<String> = std::env::args().collect();
    let frames: usize = a.get(1).and_then(|s| s.parse().ok()).unwrap_or(5);
    let all = std::thread::available_parallelism().map(|n| n.get()).unwrap_or(1);
    let tmax: usize = a.get(2).and_then(|s| s.parse().ok()).filter(|&t| t > 0).unwrap_or(all);
    let bytes = LINES * LINE;
    println!("ddr5-bench: {} MB working set, {frames} frames per point, {all} hardware threads", bytes / 1_000_000);
    let mut cur = vec![0u8; bytes];
    let mut seed = 0x9e37_79b9_7f4a_7c15u64;
    for w in cur.chunks_exact_mut(8) { w.copy_from_slice(&xs(&mut seed).to_le_bytes()); }
    let mut mirror = cur.clone();

    // raw bandwidth reference: full 1 GB copy
    for &t in &[1usize, tmax] {
        let t0 = Instant::now();
        for _ in 0..3 { copy_all(&cur, &mut mirror, t); }
        let s = t0.elapsed().as_secs_f64() / 3.0;
        println!("full 1 GB copy, {t:2} thread(s): {:.3} s  ({:.1} GB/s)", s, bytes as f64 / s / 1e9);
    }

    println!("\nfind-what-changed (diff + update mirror), seconds per frame");
    println!("changed   threads   wall s   CPU-equiv s   changed lines");
    for &permille in &[1u64, 10, 100, 300, 500] {
        let k = (LINES as u64 * permille / 1000) as usize;
        for &t in &[1usize, tmax] {
            let mut tot = 0.0; let mut lines = 0u64;
            for _ in 0..frames {
                for _ in 0..k { // producer: random whole-line writes with fresh data (untimed)
                    let l = (xs(&mut seed) % LINES as u64) as usize;
                    for w in cur[l * LINE..(l + 1) * LINE].chunks_exact_mut(8) { w.copy_from_slice(&xs(&mut seed).to_le_bytes()); }
                }
                let t0 = Instant::now();
                lines += diff_sync(&cur, &mut mirror, t);
                tot += t0.elapsed().as_secs_f64();
            }
            assert!(cur == mirror, "mirror mismatch");
            let w = tot / frames as f64;
            println!("{:5.1} %   {t:5}   {w:8.3}   {:9.3}     {:10}", permille as f64 / 10.0, w * t as f64, lines / frames as u64);
        }
    }
    println!("\n(mirror == data checked after every point; CPU-equiv = wall x threads, an upper bound)");
}
