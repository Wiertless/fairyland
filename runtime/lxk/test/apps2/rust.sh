# Rust: rustc a program (threads, channels, TCP, unix sockets, processes), then a cargo project without the network
. "$(dirname "$0")/lib2.sh"
export CARGO_HOME=$D/cargo
cat > main.rs <<'M'
use std::io::{Read, Write};
use std::net::{TcpListener, TcpStream};
use std::os::unix::net::UnixStream;
use std::process::{Command, Stdio};
use std::sync::{mpsc, Arc, Mutex};
use std::thread;

fn main() {
    let (tx, rx) = mpsc::channel();
    let n = Arc::new(Mutex::new(0));
    let hs: Vec<_> = (1..=64).map(|i| { let tx = tx.clone(); let n = n.clone(); thread::spawn(move || { *n.lock().unwrap() += 1; tx.send(i).unwrap() }) }).collect();
    drop(tx);
    let s: u32 = rx.iter().sum();
    for h in hs { h.join().unwrap() }
    println!("{} {}", s, *n.lock().unwrap());
    let l = TcpListener::bind("127.0.0.1:0").unwrap();
    let a = l.local_addr().unwrap();
    let t = thread::spawn(move || { let (mut c, _) = l.accept().unwrap(); c.write_all(b"tcp").unwrap() });
    let mut got = String::new();
    TcpStream::connect(a).unwrap().read_to_string(&mut got).unwrap();
    t.join().unwrap();
    let (mut x, mut y) = UnixStream::pair().unwrap();
    x.write_all(b"pair").unwrap();
    drop(x);
    y.read_to_string(&mut got).unwrap();
    println!("{got}");
    let mut c = Command::new("tr").args(["a-z", "A-Z"]).stdin(Stdio::piped()).stdout(Stdio::piped()).spawn().unwrap();
    c.stdin.take().unwrap().write_all(b"child").unwrap();
    let o = c.wait_with_output().unwrap();
    println!("{} {}", String::from_utf8(o.stdout).unwrap(), o.status);
    println!("{}", std::panic::catch_unwind(|| panic!("boom")).is_err());
    println!("{}", std::fs::read_link("/proc/self/exe").unwrap().file_name().unwrap().to_str().unwrap());
}
M
chk rustc timeout 300 rustc -O main.rs
is run '2080 64
tcppair
CHILD exit status: 0
true
main' sh -c './main 2>/dev/null'
chk cargo-new cargo new -q --vcs none proj
cd proj
cat > src/main.rs <<'M'
pub fn add(a: u32, b: u32) -> u32 { a + b }
fn main() { println!("cargo {}", add(40, 2)) }
#[cfg(test)]
mod tests {
    #[test]
    fn adds() { assert_eq!(super::add(2, 2), 4) }
}
M
is cargo-run 'cargo 42' timeout 300 cargo run -q --offline
is cargo-test ok sh -c 'timeout 300 cargo test --offline >t.log 2>&1 && grep -q "test result: ok. 1 passed" t.log && echo ok || cat t.log'
is cargo-release 'cargo 42' sh -c 'timeout 300 cargo build -q --release --offline && ./target/release/proj'
is cargo-fresh ok sh -c 'cargo build --release --offline 2>&1 | grep -q Compiling || echo ok'
finish
