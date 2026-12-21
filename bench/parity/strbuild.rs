use std::env;


#[inline(never)]
fn kernel(r: i64) -> i64 {
    let mut acc: i64 = 0;
    let mut k: i64 = 0;
    while k < r {
        let mut s: String = String::new();
        let mut i: i64 = 0;
        while i < 200 { s.push_str("ab"); s.push('c'); i += 1; }
        let bytes: &[u8] = s.as_bytes();
        acc = acc + (s.len() as i64) + (bytes[(k % 600) as usize] as i64);
        k += 1;
    }
    acc
}
fn main(){ let r:i64=env::args().nth(1).unwrap_or("1".into()).parse().unwrap(); println!("{}", kernel(r)); }
