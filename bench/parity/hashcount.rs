use std::env;
use std::collections::HashMap;

#[inline(never)]
fn kernel(r: i64) -> i64 {
    let mut acc: i64 = 0;
    let mut k: i64 = 0;
    while k < r {
        let mut m: HashMap<i64, i64> = HashMap::new();
        let mut i: i64 = 0;
        while i < 1000 { let key: i64 = (i * 7919 + k) % 503; *m.entry(key).or_insert(0) += i; i += 1; }
        let mut j: i64 = 0;
        while j < 503 { match m.get(&j) { Some(x) => { acc = acc ^ *x; } None => {} } j += 1; }
        k += 1;
    }
    acc
}
fn main(){ let r:i64=env::args().nth(1).unwrap_or("1".into()).parse().unwrap(); println!("{}", kernel(r)); }
