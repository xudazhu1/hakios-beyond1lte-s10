use std::path::PathBuf;

fn embedded(var: &str, out: &str) {
    println!("cargo:rerun-if-env-changed={var}");
    let path = match std::env::var_os(var) {
        Some(path) if !path.is_empty() => PathBuf::from(path),
        _ => {
            let empty = PathBuf::from(std::env::var_os("OUT_DIR").unwrap()).join(out);
            std::fs::write(&empty, b"").unwrap();
            empty
        }
    };
    println!("cargo:rerun-if-changed={}", path.display());
    println!("cargo:rustc-env={out}={}", path.display());
}

fn main() {
    embedded("M2V_FIXTURE_AIR", "NMB_FIXTURE_AIR");
    embedded("M2V_FC_AIR", "NMB_FC_AIR");
    embedded("M2V_SCANOUT_AIR", "NMB_SCANOUT_AIR");
    embedded("M2V_YCBCR_AIR", "NMB_YCBCR_AIR");
    println!("cargo:rerun-if-env-changed=M2V_RUNTIME_ID");
    println!(
        "cargo:rustc-env=NMB_RUNTIME_ID={}",
        std::env::var("M2V_RUNTIME_ID").unwrap_or_else(|_| "m2v-v2".into())
    );
    println!("cargo:rerun-if-env-changed=M2V_INSTALL_NAME");
    if let Ok(name) = std::env::var("M2V_INSTALL_NAME") {
        println!("cargo:rustc-cdylib-link-arg=-Wl,-install_name,{name}");
    }
}
