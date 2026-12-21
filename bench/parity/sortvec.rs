use std::env;


#[inline(never)]
fn kernel(r: i64) -> i64 {
    let mut acc: i64 = 0;
    let mut k: i64 = 0;
    while k < r {
        let mut v: Vec<i64> = Vec::new();
        let mut i: i64 = 0;
        while i < 2000 { v.push((i * 7919 + k * 31) % 10007); i += 1; }
        v.sort();
        acc = acc ^ v[1000] ^ v[0];
        k += 1;
    }
    acc
}
fn main(){ let r:i64=env::args().nth(1).unwrap_or("1".into()).parse().unwrap(); println!("{}", kernel(r)); }
