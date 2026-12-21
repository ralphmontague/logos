use std::env;


enum Tree { Leaf, Node(Box<Tree>, i64, Box<Tree>) }
fn build(d: i64, v: i64) -> Tree { if d == 0 { Tree::Leaf } else { Tree::Node(Box::new(build(d - 1, v * 2)), v, Box::new(build(d - 1, v * 2 + 1))) } }
fn sum(t: &Tree) -> i64 { match t { Tree::Leaf => 0, Tree::Node(l, v, r) => sum(l) + *v + sum(r) } }
#[inline(never)]
fn kernel(r: i64) -> i64 {
    let mut acc: i64 = 0;
    let mut k: i64 = 0;
    while k < r { let t: Tree = build(10, k); acc = acc ^ sum(&t); k += 1; }
    acc
}
fn main(){ let r:i64=env::args().nth(1).unwrap_or("1".into()).parse().unwrap(); println!("{}", kernel(r)); }
