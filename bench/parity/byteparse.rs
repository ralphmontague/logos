use std::env;


#[inline(never)]
fn kernel(r: i64) -> i64 {
    let text: &[u8] = "12 345 6789 0 42 1000000 7 99 31415 2718 ".as_bytes();
    let mut acc: i64 = 0;
    let mut k: i64 = 0;
    while k < r {
        let mut cur: i64 = 0; let mut tot: i64 = 0;
        for b in text.iter() { if *b == 32 { tot = tot + cur; cur = 0; } else { cur = cur * 10 + (*b - 48) as i64; } }
        acc = acc ^ (tot + k);
        k += 1;
    }
    acc
}
fn main(){ let r:i64=env::args().nth(1).unwrap_or("1".into()).parse().unwrap(); println!("{}", kernel(r)); }
