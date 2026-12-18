// M2 early check (PC only): host cost to apply card deltas to a 1 GiB mirror.
// Delta format: [u32 line index] list + 64 B payload per dirty line (as the card would DMA it).
use std::time::Instant;
const LINES: usize = (1 << 30) / 64;
fn xs(x: &mut u64) -> u64 { *x ^= *x << 13; *x ^= *x >> 7; *x ^= *x << 17; *x }
fn main() {
    let mut mirror = vec![0u64; LINES * 8];
    for (i, w) in mirror.iter_mut().enumerate() { *w = i as u64; } // touch every page
    let mut seed = 0x2545_f491_4f6c_dd1du64;
    for &p in &[0.001f64, 0.01, 0.10, 0.50] {
        let n = (p * LINES as f64) as usize;
        // random distinct-ish lines, sorted as a card walking pages in order would send them
        let mut idx: Vec<u32> = (0..n).map(|_| (xs(&mut seed) % LINES as u64) as u32).collect();
        idx.sort_unstable(); idx.dedup();
        let payload: Vec<u64> = (0..idx.len() * 8).map(|_| xs(&mut seed)).collect();
        let mut best = f64::MAX;
        for _ in 0..5 {
            let t = Instant::now();
            for (k, &l) in idx.iter().enumerate() {
                let d = l as usize * 8;
                mirror[d..d + 8].copy_from_slice(&payload[k * 8..k * 8 + 8]);
            }
            best = best.min(t.elapsed().as_secs_f64());
        }
        std::hint::black_box(&mirror);
        println!("{:>5}% lines ({:>8} lines): apply {:8.3} ms  = {:6.2} ns/line", p * 100.0, idx.len(), best * 1e3, best * 1e9 / idx.len() as f64);
    }
}
