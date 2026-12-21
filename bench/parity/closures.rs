use std::env;


fn apply<F: Fn(i64) -> i64>(f: F, n: i64) -> i64 { let mut s: i64 = 0; let mut i: i64 = 0; while i < n { s = s + f(i); i += 1; } s }
#[inline(never)]
fn kernel(r: i64) -> i64 {
    let mut acc: i64 = 0;
    let mut k: i64 = 0;
    while k < r {
        let m: i64 = k % 5 + 1;
        acc = acc ^ apply(|x| x * m + (x >> 2), 1000);
        let bf: Box<dyn Fn(i64) -> i64> = Box::new(move |x| x + m);
        acc = acc + bf(k);
        k += 1;
    }
    acc
}
fn main(){ let r:i64=env::args().nth(1).unwrap_or("1".into()).parse().unwrap(); println!("{}", kernel(r)); }
