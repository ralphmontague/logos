use std::env;
#[inline(never)]
fn kernel(r: i64) -> i64 {
    let mut v: Vec<i64> = Vec::new();
    let mut i: i64 = 0;
    while i < 4096 { v.push((i * 7919) % 1000); i += 1; }
    let mut acc: i64 = 0;
    let mut k: i64 = 0;
    while k < r {
        let s: i64 = v.iter().map(|x| *x * 2 + k).filter(|x| *x % 3 == 0).sum();
        acc = acc ^ s;
        k += 1;
    }
    acc
}
fn main(){ let r:i64=env::args().nth(1).unwrap_or("1".into()).parse().unwrap(); println!("{}", kernel(r)); }
