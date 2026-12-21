use std::env;


enum Op { Push(i64), Add, Mul, Dup, Drop }
#[inline(never)]
fn kernel(r: i64) -> i64 {
    let mut prog: Vec<Op> = Vec::new();
    let mut i: i64 = 0;
    while i < 200 { prog.push(Op::Push(i % 7)); prog.push(Op::Dup); prog.push(Op::Mul); prog.push(Op::Push(3)); prog.push(Op::Add); if i % 2 == 0 { prog.push(Op::Add); } else { prog.push(Op::Drop); } i += 1; }
    let mut acc: i64 = 0;
    let mut k: i64 = 0;
    while k < r {
        let mut st: Vec<i64> = Vec::new();
        st.push(k);
        for op in prog.iter() {
            match op {
                Op::Push(v) => st.push(*v),
                Op::Add => { let a = st.pop().unwrap(); let b = st.pop().unwrap(); st.push(a.wrapping_add(b)); }
                Op::Mul => { let a = st.pop().unwrap(); let b = st.pop().unwrap(); st.push(a.wrapping_mul(b)); }
                Op::Dup => { let a = st[st.len() - 1]; st.push(a); }
                Op::Drop => { st.pop(); }
            }
        }
        acc = acc ^ st[st.len() - 1];
        k += 1;
    }
    acc
}
fn main(){ let r:i64=env::args().nth(1).unwrap_or("1".into()).parse().unwrap(); println!("{}", kernel(r)); }
