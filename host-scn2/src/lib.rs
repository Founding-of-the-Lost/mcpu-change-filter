//! scn2-host library: card access for the v38 1 GB experiment (SCN2 change filter over DDR3, fenced ring DMA).
//!
//!   scn2 info                                  card + driver state
//!   scn2 verify FRAMES [permille=10] [every=100] [run=1]
//!        INIT, FULL -> mirror, then FRAMES x (producer frame, DELTA -> mirror); every EVERY frames and at the end
//!        a FULL readback into a second buffer must equal the mirror byte for byte. Ends with a negative control.
//!   scn2 bench PERMILLE [frames_ab=3] [frames_c=20] [run=1]
//!        same producer frames (same seed) in three modes: A full copy, B full copy + CPU diff, C card deltas.
//!
//! The card writes only into the driver's ring (the driver armed it; user mode cannot change where). The host copies
//! ring bytes out with DMA_COPY and returns credit by writing the read pointer (0x450).
use std::ffi::c_void;
use std::io;
use std::time::{Duration, Instant};

pub const IOCTL_READ32: u32 = 0x8337_6000;
pub const IOCTL_WRITE32: u32 = 0x8337_e004;
pub const IOCTL_DMA_INFO: u32 = 0x8337_6010;
pub const IOCTL_DMA_COPY: u32 = 0x8337_6016;
pub const LINES: usize = 16_252_928; // 992 MiB of 64-byte lines
pub const GROUPS: usize = LINES / 32;

#[link(name = "kernel32")]
extern "system" {
    fn CreateFileW(name: *const u16, access: u32, share: u32, sa: *mut c_void, disp: u32, flags: u32, template: *mut c_void) -> *mut c_void;
    fn DeviceIoControl(h: *mut c_void, code: u32, inb: *const c_void, inn: u32, outb: *mut c_void, outn: u32, ret: *mut u32, ov: *mut c_void) -> i32;
    fn CloseHandle(h: *mut c_void) -> i32;
    fn GetCurrentProcess() -> *mut c_void;
    fn GetProcessTimes(p: *mut c_void, c: *mut u64, e: *mut u64, k: *mut u64, u: *mut u64) -> i32;
}

pub fn cpu_s() -> f64 {
    let (mut c, mut e, mut k, mut u) = (0u64, 0u64, 0u64, 0u64);
    // SAFETY: pseudo-handle of this process; four valid out-pointers.
    unsafe { GetProcessTimes(GetCurrentProcess(), &mut c, &mut e, &mut k, &mut u) };
    (k + u) as f64 * 1e-7
}

pub fn err(m: String) -> io::Error {
    io::Error::new(io::ErrorKind::Other, m)
}

pub struct Card {
    pub h: *mut c_void,
    pub swap: bool,
    pub ring: u32,
    pub rp: u32,
    pub chunk: Vec<u8>,
    /// optional per-sync heat map: heat[group / heat_div] += 1 for every line received (empty = off)
    pub heat: Vec<u32>,
    pub heat_div: u32,
    /// sleep ~1 ms between polls instead of spinning (lower host CPU, slightly later wake-up)
    pub poll_sleep: bool,
}

impl Drop for Card {
    fn drop(&mut self) {
        // SAFETY: handle from CreateFileW, closed once.
        unsafe { CloseHandle(self.h) };
    }
}

#[derive(Default, Clone, Copy)]
pub struct SyncStats {
    pub bytes: u64,
    pub lines: u64,
    pub groups: u64,
    pub ops: u32,
    /// seconds from the sync command to the first ring data seen by the host
    pub first_s: f64,
    /// seconds from the sync command until END was parsed (before the final idle/counter checks)
    pub data_s: f64,
}

/// Streaming parser of the SCN2 ring format, writing lines straight into a mirror.
struct Parser<'a> {
    mirror: &'a mut [u8],
    hdr: [u8; 8],
    hn: usize,
    grp: u64,
    mask: u32,
    line: Option<u64>,
    ln: usize,
    end: Option<u32>,
    st: SyncStats,
    heat: Vec<u32>,
    heat_div: u64,
}

impl<'a> Parser<'a> {
    fn new(mirror: &'a mut [u8]) -> Self {
        Parser { mirror, hdr: [0; 8], hn: 0, grp: 0, mask: 0, line: None, ln: 0, end: None, st: SyncStats::default(), heat: Vec::new(), heat_div: 1 }
    }
    fn next_line(&mut self) {
        if self.mask != 0 {
            let b = self.mask.trailing_zeros();
            self.mask &= self.mask - 1;
            self.line = Some(self.grp * 32 + b as u64);
            self.ln = 0;
            if let Some(h) = self.heat.get_mut((self.grp / self.heat_div) as usize) {
                *h += 1;
            }
        } else {
            self.line = None;
        }
    }
    fn feed(&mut self, mut d: &[u8]) -> io::Result<()> {
        self.st.bytes += d.len() as u64;
        while !d.is_empty() {
            if self.end.is_some() {
                return Err(err(format!("{} bytes after END", d.len())));
            }
            if let Some(l) = self.line {
                let n = (64 - self.ln).min(d.len());
                let o = l as usize * 64 + self.ln;
                self.mirror[o..o + n].copy_from_slice(&d[..n]);
                self.ln += n;
                d = &d[n..];
                if self.ln == 64 {
                    self.st.lines += 1;
                    self.next_line();
                }
                continue;
            }
            let n = (8 - self.hn).min(d.len());
            self.hdr[self.hn..self.hn + n].copy_from_slice(&d[..n]);
            self.hn += n;
            d = &d[n..];
            if self.hn == 8 {
                self.hn = 0;
                let g = u32::from_le_bytes([self.hdr[0], self.hdr[1], self.hdr[2], self.hdr[3]]);
                let m = u32::from_le_bytes([self.hdr[4], self.hdr[5], self.hdr[6], self.hdr[7]]);
                if g == 0xffff_ffff {
                    self.end = Some(m);
                    self.st.ops = m;
                } else {
                    if g as usize >= GROUPS || m == 0 {
                        return Err(err(format!("bad record header group {g:#x} mask {m:#x}")));
                    }
                    self.grp = g as u64;
                    self.mask = m;
                    self.st.groups += 1;
                    self.next_line();
                }
            }
        }
        Ok(())
    }
}

impl Card {
    pub fn open() -> io::Result<Self> {
        let name: Vec<u16> = "\\\\.\\McpuBar0\0".encode_utf16().collect();
        // SAFETY: NUL-terminated name.
        let h = unsafe { CreateFileW(name.as_ptr(), 0xC000_0000, 0, std::ptr::null_mut(), 3, 0, std::ptr::null_mut()) };
        if h as isize == -1 {
            return Err(io::Error::last_os_error());
        }
        let mut c = Card { h, swap: false, ring: 0, rp: 0, chunk: vec![0u8; 1 << 20], heat: Vec::new(), heat_div: 1, poll_sleep: false };
        let m = c.r32(0)?;
        if m == 0x3150_434du32.swap_bytes() {
            c.swap = true;
        } else if m != 0x3150_434d {
            return Err(err(format!("not an MCP1 mailbox: {m:#x}")));
        }
        let id = c.s(0x00)?;
        if id != 0x324e_4353 {
            return Err(err(format!("no SCN2 at 0x400 (read {id:#x}): not a v38 image")));
        }
        let (_, size, armed, ..) = c.dma_info()?;
        if !armed || size < 4096 + 65536 {
            return Err(err(format!("driver has not armed the ring (armed {armed}, size {size})")));
        }
        c.ring = size - 4096;
        if !c.ring.is_power_of_two() {
            return Err(err(format!("ring size {} not a power of two", c.ring)));
        }
        Ok(c)
    }
    pub fn rd(&mut self, off: u32, out: &mut [u32]) -> io::Result<()> {
        let req = [off, out.len() as u32];
        let mut got = 0u32;
        // SAFETY: valid buffers for the synchronous call.
        let ok = unsafe { DeviceIoControl(self.h, IOCTL_READ32, req.as_ptr() as *const c_void, 8, out.as_mut_ptr() as *mut c_void, (out.len() * 4) as u32, &mut got, std::ptr::null_mut()) };
        if ok == 0 || got as usize != out.len() * 4 {
            return Err(io::Error::last_os_error());
        }
        if self.swap {
            out.iter_mut().for_each(|v| *v = v.swap_bytes());
        }
        Ok(())
    }
    pub fn r32(&mut self, off: u32) -> io::Result<u32> {
        let mut v = [0u32];
        self.rd(off, &mut v)?;
        Ok(v[0])
    }
    pub fn w32(&mut self, off: u32, v: u32) -> io::Result<()> {
        let buf = [off, 1, if self.swap { v.swap_bytes() } else { v }];
        let mut got = 0u32;
        // SAFETY: valid buffer for the synchronous call.
        let ok = unsafe { DeviceIoControl(self.h, IOCTL_WRITE32, buf.as_ptr() as *const c_void, 12, std::ptr::null_mut(), 0, &mut got, std::ptr::null_mut()) };
        if ok == 0 {
            return Err(io::Error::last_os_error());
        }
        Ok(())
    }
    pub fn s(&mut self, off: u32) -> io::Result<u32> {
        self.r32(0x400 + off)
    }
    pub fn sw(&mut self, off: u32, v: u32) -> io::Result<()> {
        self.w32(0x400 + off, v)
    }
    pub fn dma_info(&mut self) -> io::Result<(u64, u32, bool, u32, u32, u32, u32)> {
        let mut o = [0u32; 8];
        let mut got = 0u32;
        // SAFETY: 32-byte output buffer.
        let ok = unsafe { DeviceIoControl(self.h, IOCTL_DMA_INFO, std::ptr::null(), 0, o.as_mut_ptr() as *mut c_void, 32, &mut got, std::ptr::null_mut()) };
        if ok == 0 || got < 32 {
            return Err(io::Error::last_os_error());
        }
        Ok(((o[0] as u64) | ((o[1] as u64) << 32), o[2], o[3] != 0, o[4], o[5], o[7], o[6]))
    }
    pub fn dma_copy(&mut self, off: u32, len: usize) -> io::Result<()> {
        let req = [off, len as u32];
        let mut got = 0u32;
        let out = self.chunk.as_mut_ptr();
        // SAFETY: chunk has at least len bytes (callers cap len at chunk.len()).
        let ok = unsafe { DeviceIoControl(self.h, IOCTL_DMA_COPY, req.as_ptr() as *const c_void, 8, out as *mut c_void, len as u32, &mut got, std::ptr::null_mut()) };
        if ok == 0 || got as usize != len {
            return Err(io::Error::last_os_error());
        }
        // This image byte-reverses every 32-bit word on the PCIe data path, for DMA writes as well as BAR
        // reads (same as v37's SCN1 DMA, see mcpu-scan dma_swap). Undo it in place.
        if self.swap {
            if off % 4 != 0 || len % 4 != 0 {
                return Err(err(format!("dma_copy off {off} len {len} not 32-bit aligned on a swapped image")));
            }
            self.chunk[..len].chunks_exact_mut(4).for_each(|w| w.reverse());
        }
        Ok(())
    }
    pub fn status(&mut self) -> io::Result<u32> {
        let r = self.ring;
        self.dma_copy(r, 8)?;
        Ok(u32::from_le_bytes([self.chunk[0], self.chunk[1], self.chunk[2], self.chunk[3]]))
    }
    pub fn wait_idle(&mut self, what: &str, limit: Duration) -> io::Result<u32> {
        let t = Instant::now();
        loop {
            let st = self.s(0x04)?;
            if st == 0xffff_ffff {
                return Err(err(format!("{what}: SCN2 not answering (bridge watchdog)")));
            }
            if st & 1 == 0 {
                return Ok(st);
            }
            if t.elapsed() > limit {
                return Err(err(format!("{what}: still busy after {limit:?} (status {st:#x})")));
            }
            if self.poll_sleep {
                std::thread::sleep(Duration::from_micros(500));
            }
        }
    }
    /// Start from the card's current ring position: anything a previous (aborted) run left in the ring is
    /// dropped by moving rp up to wp. Only when the card is idle and the status page agrees with the live register.
    pub fn adopt_ring(&mut self) -> io::Result<()> {
        // A host that went away in the middle of a sync leaves the card busy with a full ring (status: busy, ring
        // not idle). Drain it: mark everything the card has written as consumed until the card finishes and idles.
        let t = Instant::now();
        let mut drained = 0u64;
        loop {
            let st = self.s(0x04)?;
            if st == 0xffff_ffff {
                return Err(err("adopt: SCN2 not answering (bridge watchdog)".into()));
            }
            if st & 1 == 0 || st & 0x6 != 0x6 {
                break; // idle, or DMA not armed (then nothing can be stuck on the ring)
            }
            let wp = self.s(0x54)?;
            if wp != self.rp {
                drained += wp.wrapping_sub(self.rp) as u64;
                self.rp = wp;
                self.sw(0x50, wp)?;
            }
            if t.elapsed() > Duration::from_secs(60) {
                return Err(err(format!("adopt: card still busy after draining {drained} bytes for 60 s (status {st:#x})")));
            }
            std::thread::sleep(Duration::from_micros(200));
        }
        if drained > 0 {
            println!("ring: drained {drained} byte(s) of an unfinished earlier sync");
        }
        self.wait_idle("adopt", Duration::from_secs(10))?;
        let live = self.s(0x54)?;
        let page = self.status()?;
        if live != page {
            return Err(err(format!("ring status page wp {page} != live wp {live}: not idle?")));
        }
        if live != self.rp {
            println!("ring: dropping {} stale byte(s) left by an earlier run (wp {live})", live.wrapping_sub(self.rp));
        }
        self.rp = live;
        self.sw(0x50, live)
    }
    pub fn ready(&mut self) -> io::Result<()> {
        let st = self.s(0x04)?;
        if st & 0x10 == 0 {
            return Err(err(format!("DDR3 not ready (status {st:#x}): run ddrinit38 first")));
        }
        Ok(())
    }
    /// FRAME or INIT: command, then wait until the card is idle; verify it actually ran.
    pub fn command(&mut self, cmd: u32) -> io::Result<()> {
        let f0 = self.s(0x1c)?;
        self.sw(0x18, cmd)?;
        self.wait_idle("command", Duration::from_secs(120))?;
        if cmd == 1 && self.s(0x1c)? != f0.wrapping_add(1) {
            return Err(err("FRAME rejected by the card".into()));
        }
        Ok(())
    }
    /// One sync (2 DELTA, 3 FULL), consuming the ring into `mirror`.
    pub fn sync(&mut self, cmd: u32, mirror: &mut [u8]) -> io::Result<SyncStats> {
        let st = self.s(0x04)?;
        if st & 0x16 != 0x16 {
            return Err(err(format!("cannot sync: status {st:#x} (need ddr ready, bus master, dma enabled)")));
        }
        let ops0 = self.s(0x58)?;
        let wp0 = self.status()?;
        if wp0 != self.rp {
            return Err(err(format!("ring not drained before sync: wp {wp0} rp {}", self.rp)));
        }
        self.sw(0x18, cmd)?;
        let mut p = Parser::new(mirror);
        p.heat = std::mem::take(&mut self.heat);
        p.heat_div = self.heat_div.max(1) as u64;
        let t = Instant::now();
        let mut first: Option<f64> = None;
        let mut idle_since: Option<Instant> = None;
        while p.end.is_none() {
            let wp = self.status()?;
            let avail = wp.wrapping_sub(self.rp);
            if avail > self.ring {
                return Err(err(format!("status wp {wp} ahead of rp {} by more than the ring", self.rp)));
            }
            if avail == 0 {
                // nothing new: is the card still working? (it may legitimately be scanning clean groups)
                if idle_since.is_none() {
                    idle_since = Some(Instant::now());
                }
                if idle_since.unwrap().elapsed() > Duration::from_secs(30) {
                    let (rp, st) = (self.rp, self.s(0x04)?);
                    return Err(err(format!("sync stalled: rp {rp} card status {st:#x}")));
                }
                if self.poll_sleep {
                    std::thread::sleep(Duration::from_micros(500));
                }
                continue;
            }
            idle_since = None;
            if first.is_none() {
                first = Some(t.elapsed().as_secs_f64());
            }
            let mut left = avail as usize;
            while left > 0 {
                let off = self.rp & (self.ring - 1);
                let n = left.min((self.ring - off) as usize).min(self.chunk.len());
                self.dma_copy(off, n)?;
                let chunk = std::mem::take(&mut self.chunk);
                let r = p.feed(&chunk[..n]);
                self.chunk = chunk;
                r?;
                self.rp = self.rp.wrapping_add(n as u32);
                left -= n;
            }
            let rp = self.rp;
            self.sw(0x50, rp)?;
        }
        self.heat = std::mem::take(&mut p.heat);
        let mut stats = p.st;
        stats.first_s = first.unwrap_or(0.0);
        stats.data_s = t.elapsed().as_secs_f64();
        self.wait_idle("sync", Duration::from_secs(10))?;
        if stats.ops != ops0.wrapping_add(1) {
            return Err(err(format!("END ops {} expected {}", stats.ops, ops0.wrapping_add(1))));
        }
        let ls = self.s(0x24)? as u64;
        if ls != stats.lines {
            return Err(err(format!("card says {ls} lines sent, ring had {}", stats.lines)));
        }
        Ok(stats)
    }
    pub fn producer(&mut self, k: u32, run: u32, mode: u32, seed: u32) -> io::Result<()> {
        self.sw(0x08, k)?;
        self.sw(0x10, run)?;
        self.sw(0x14, mode)?;
        self.sw(0x0c, seed)?;
        if self.s(0x08)? != k || self.s(0x10)? != run || self.s(0x0c)? != seed {
            return Err(err("producer parameters not accepted".into()));
        }
        Ok(())
    }
}

pub fn big() -> Vec<u8> {
    vec![0u8; LINES * 64]
}

pub fn diff_lines(a: &[u8], b: &[u8]) -> (u64, Option<usize>) {
    let mut n = 0u64;
    let mut first = None;
    for (i, (x, y)) in a.chunks_exact(64).zip(b.chunks_exact(64)).enumerate() {
        if x != y {
            n += 1;
            if first.is_none() {
                first = Some(i);
            }
        }
    }
    (n, first)
}

#[cfg(test)]
mod tests {
    use super::*;
    fn rec(out: &mut Vec<u8>, g: u32, m: u32, fill: impl Fn(u64) -> u8) {
        out.extend_from_slice(&g.to_le_bytes());
        out.extend_from_slice(&m.to_le_bytes());
        let mut mm = m;
        while mm != 0 {
            let b = mm.trailing_zeros();
            mm &= mm - 1;
            let l = g as u64 * 32 + b as u64;
            out.extend((0..64).map(|i| fill(l * 64 + i)));
        }
    }
    #[test]
    fn parser_chunked() {
        let f = |o: u64| (o.wrapping_mul(2654435761) >> 7) as u8;
        let mut s = Vec::new();
        rec(&mut s, 0, 0x8000_0001, f);
        rec(&mut s, 5, 0xffff_ffff, f);
        rec(&mut s, (GROUPS - 1) as u32, 0x0000_0100, f);
        s.extend_from_slice(&0xffff_ffffu32.to_le_bytes());
        s.extend_from_slice(&42u32.to_le_bytes());
        for chunk in [1usize, 3, 7, 8, 64, 65, 4096] {
            let mut mirror = vec![0u8; LINES * 64];
            let mut p = Parser::new(&mut mirror);
            for c in s.chunks(chunk) {
                p.feed(c).unwrap();
            }
            assert_eq!(p.end, Some(42));
            assert_eq!((p.st.lines, p.st.groups, p.st.bytes), (35, 3, s.len() as u64));
            let st = p.st;
            let _ = st;
            for l in [0u64, 31, 160, 191, (GROUPS as u64 - 1) * 32 + 8] {
                assert!((0..64).all(|i| mirror[(l * 64 + i) as usize] == f(l * 64 + i)), "line {l} chunk {chunk}");
            }
            assert!(mirror[64..64 * 31].iter().all(|&b| b == 0));
        }
    }
    #[test]
    fn parser_rejects() {
        let mut mirror = vec![0u8; LINES * 64];
        let mut bad = Vec::new();
        bad.extend_from_slice(&(GROUPS as u32).to_le_bytes());
        bad.extend_from_slice(&1u32.to_le_bytes());
        assert!(Parser::new(&mut mirror).feed(&bad).is_err());
        let mut z = Vec::new();
        z.extend_from_slice(&3u32.to_le_bytes());
        z.extend_from_slice(&0u32.to_le_bytes());
        assert!(Parser::new(&mut mirror).feed(&z).is_err());
        let mut e = Vec::new();
        e.extend_from_slice(&0xffff_ffffu32.to_le_bytes());
        e.extend_from_slice(&1u32.to_le_bytes());
        e.push(0);
        assert!(Parser::new(&mut mirror).feed(&e).is_err());
    }
}
