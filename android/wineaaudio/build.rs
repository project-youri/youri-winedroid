fn main() {
    println!("cargo:rerun-if-env-changed=NTDLL_DIR");
    if std::env::var("CARGO_CFG_TARGET_OS").as_deref() == Ok("android") {
        println!("cargo:rustc-link-lib=aaudio");
        // no std, so libc is linked by hand; a symbol left unresolved fails the build, not the game
        println!("cargo:rustc-link-lib=c");
        println!("cargo:rustc-link-arg=-Wl,--no-undefined");
        // the Nt* calls come from Wine's own ntdll.so, built just before this
        let ntdll = std::env::var("NTDLL_DIR").expect("NTDLL_DIR: directory of the built ntdll.so");
        println!("cargo:rustc-link-search=native={ntdll}");
        println!("cargo:rustc-link-arg=-l:ntdll.so");
    }
}
