use std::env;


#[inline(never)]
fn kernel(r: i64) -> i64 {
    let n: usize = 64;
    let mut g: Vec<Vec<i64>> = Vec::new();
    let mut y: usize = 0;
    while y < n { let mut row: Vec<i64> = Vec::new(); let mut x: usize = 0; while x < n { row.push(((x * 7 + y * 13) % 10) as i64); x += 1; } g.push(row); y += 1; }
    let mut acc: i64 = 0;
    let mut k: i64 = 0;
    while k < r {
        let mut s: i64 = 0;
        let mut y2: usize = 1;
        while y2 < n - 1 {
            let mut x2: usize = 1;
            while x2 < n - 1 { s = s + g[y2 - 1][x2] + g[y2 + 1][x2] + g[y2][x2 - 1] + g[y2][x2 + 1] - 4 * g[y2][x2]; x2 += 1; }
            y2 += 1;
        }
        g[(k as usize) % n][(k as usize * 3) % n] += 1;
        acc = acc ^ s;
        k += 1;
    }
    acc
}
fn main(){ let r:i64=env::args().nth(1).unwrap_or("1".into()).parse().unwrap(); println!("{}", kernel(r)); }
