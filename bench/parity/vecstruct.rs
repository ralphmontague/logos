use std::env;


struct P { x: f64, y: f64, w: i64 }
#[inline(never)]
fn kernel(r: i64) -> i64 {
    let mut ps: Vec<P> = Vec::new();
    let mut i: i64 = 0;
    while i < 1024 { ps.push(P { x: i as f64, y: (i * 3) as f64, w: i % 17 }); i += 1; }
    let mut acc: i64 = 0;
    let mut k: i64 = 0;
    while k < r {
        let mut sx: f64 = 0.0;
        for p in ps.iter() { sx = sx + p.x * (p.w as f64) - p.y; }
        for p in ps.iter_mut() { p.w = (p.w + 1) % 17; }
        acc = acc ^ (sx as i64);
        k += 1;
    }
    acc
}
fn main(){ let r:i64=env::args().nth(1).unwrap_or("1".into()).parse().unwrap(); println!("{}", kernel(r)); }
