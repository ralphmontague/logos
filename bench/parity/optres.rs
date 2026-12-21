use std::env;


fn half(x: i64) -> Option<i64> { if x % 2 == 0 { Some(x / 2) } else { None } }
fn check(x: i64) -> Result<i64, i64> { if x % 7 == 3 { Err(x) } else { Ok(x + 1) } }
#[inline(never)]
fn kernel(r: i64) -> i64 {
    let mut acc: i64 = 0;
    let mut k: i64 = 0;
    while k < r {
        let mut i: i64 = 0;
        while i < 1000 {
            let a: i64 = half(i + k).map(|y| y * 3).unwrap_or(7);
            let b: i64 = match check(a) { Ok(v) => v, Err(e) => e * 2 };
            acc = acc + b;
            i += 1;
        }
        k += 1;
    }
    acc
}
fn main(){ let r:i64=env::args().nth(1).unwrap_or("1".into()).parse().unwrap(); println!("{}", kernel(r)); }
