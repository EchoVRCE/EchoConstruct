//! Guards the host's memory: what a loaded file says it keeps is never less than what it keeps.
#![cfg(feature = "programs")]

use echo_script::{Call, Host as Server, HostStep, Limits};
use echo_server_map::{Capability, Host, load, programs};
use std::alloc::{GlobalAlloc, Layout, System};
use std::sync::atomic::{AtomicUsize, Ordering::Relaxed};

struct Counting;

static KEPT: AtomicUsize = AtomicUsize::new(0);

unsafe impl GlobalAlloc for Counting {
    unsafe fn alloc(&self, layout: Layout) -> *mut u8 {
        KEPT.fetch_add(layout.size(), Relaxed);
        unsafe { System.alloc(layout) }
    }

    unsafe fn dealloc(&self, at: *mut u8, layout: Layout) {
        KEPT.fetch_sub(layout.size(), Relaxed);
        unsafe { System.dealloc(at, layout) }
    }
}

#[global_allocator]
static COUNTING: Counting = Counting;

struct Nobody;

impl Server for Nobody {
    fn steps() -> &'static [HostStep<Self>] {
        const { &[HostStep::act("Say", &["n"], |_, _: &Call| echo_script::Act::Done)] }
    }
}

/// What the file keeps, and what it says.
fn kept(json: &serde_json::Value) -> (usize, usize) {
    let bytes = json.to_string().into_bytes();
    let host = Host { have: &Capability::ALL, stock: &[], allowed: &[] };
    let before = KEPT.load(Relaxed);
    let mut loaded = load(&bytes, &host).unwrap_or_else(|p| panic!("{p:?}"));
    let programs = programs::load::<Nobody>(&mut loaded, &Limits { allow_missing_steps: true, ..Limits::default() })
        .unwrap_or_else(|p| panic!("{p:?}"));
    let after = KEPT.load(Relaxed);
    let says = loaded.bytes;
    drop((loaded, programs));
    (after - before, says)
}

fn base64(bytes: &[u8]) -> String {
    const DIGITS: &[u8; 64] = b"ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    let mut out = String::new();
    for part in bytes.chunks(3) {
        let bits = (0..3).fold(0u32, |v, i| v << 8 | u32::from(part.get(i).copied().unwrap_or(0)));
        out.extend((0..4).map(|i| if i <= part.len() { char::from(DIGITS[(bits >> (18 - 6 * i) & 63) as usize]) } else { '=' }));
    }
    out
}

#[test]
fn a_file_keeps_no_more_than_it_says() {
    use serde_json::json;
    use sha2::{Digest, Sha256};

    let yard: serde_json::Value = serde_json::from_str(include_str!("../examples/koth_yard.server.json")).unwrap();
    let main = yard["ids"]["levels"][0]["id"].clone();

    let mut many = yard.clone();
    let name = |k: u64| format!("{:016x}", 0x7000_0000_0000_0000 + k);
    many["ids"]["others"] = (0..2048).map(|k| json!({"name": name(k), "level": main})).collect();
    many["scripts"]["parts"] =
        (0..400).map(|k| json!({"object": name(k), "has": vec![json!({"type": name(1), "name": name(2)}); 100]})).collect();

    // Values and steps as short as they can be written.
    let mut dense = yard.clone();
    let steps: Vec<_> = (0..9_000).map(|k| json!({"id": format!("{k:x}"), "do": "Say"})).collect();
    let values: Vec<_> = (0..10_000).map(|_| json!(["op", "AddIntegers", {"a": {"i": 1}, "b": {"i": 2}}])).collect();
    let vars: Vec<_> = (0..256).map(|k| json!({"name": format!("{k:x}"), "type": "int"})).collect();
    let text = json!({"program": 1, "name": "dense", "threads": 1, "vars": vars, "functions": [], "starts": [{"on": "start", "step": 0}], "steps": steps, "values": values}).to_string();
    let digest: String = Sha256::digest(&text).iter().map(|b| format!("{b:02x}")).collect();
    let id = dense["scripts"]["run"][0]["program"].clone();
    dense["scripts"]["programs"] = json!([{"id": id, "packing": "zstd+base64", "size": text.len(), "sha256": digest, "data": base64(&zstd::bulk::compress(text.as_bytes(), 3).unwrap())}]);
    let mut run = dense["scripts"]["run"][0].clone();
    run["set"] = json!({});
    dense["scripts"]["run"] = json!([run]);
    let mut starts = dense.clone();
    let set: serde_json::Map<_, _> = (0..256).map(|k| (format!("{k:x}"), json!({"i": 1}))).collect();
    run["set"] = set.into();
    // Running so many would take too much: they are for a game type no mode has.
    run["gametypes"] = json!(["social_2.0_npe"]);
    starts["scripts"]["run"].as_array_mut().unwrap().extend((0..400).map(|k| {
        run["module"] = name(k).into();
        run.clone()
    }));

    for (what, json) in
        [("a small map", &yard), ("many objects and parts", &many), ("a dense program", &dense), ("many start values", &starts)]
    {
        let (kept, says) = kept(json);
        println!("{what}: keeps {kept}, says {says}");
        assert!(kept <= says, "{what}: keeps {kept}, says {says}");
    }
}
