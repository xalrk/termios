use std::collections::BTreeMap;

fn main() {
    let mut counts = BTreeMap::new();
    for word in "a b a c a b".split_whitespace() {
        *counts.entry(word).or_insert(0) += 1;
    }
    println!("hello from Rust: {:?}", counts);
}
