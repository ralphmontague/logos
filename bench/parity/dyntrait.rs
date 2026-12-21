use std::env;


trait Shape { fn area(&self) -> i64; }
struct Sq { s: i64 }
struct Rc2 { w: i64, h: i64 }
impl Shape for Sq { fn area(&self) -> i64 { self.s * self.s } }
impl Shape for Rc2 { fn area(&self) -> i64 { self.w * self.h } }
#[inline(never)]
fn kernel(r: i64) -> i64 {
    let mut v: Vec<Box<dyn Shape>> = Vec::new();
    let mut i: i64 = 0;
    while i < 256 { if i % 3 == 0 { v.push(Box::new(Sq { s: i })); } else { v.push(Box::new(Rc2 { w: i, h: 3 })); } i += 1; }
    let mut acc: i64 = 0;
    let mut k: i64 = 0;
    while k < r {
        let mut j: usize = 0;
        while j < v.len() { acc = acc + v[j].area() + k; j += 1; }
        k += 1;
    }
    acc
}
fn main(){ let r:i64=env::args().nth(1).unwrap_or("1".into()).parse().unwrap(); println!("{}", kernel(r)); }
