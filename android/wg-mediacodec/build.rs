fn main() {
    if std::env::var("CARGO_CFG_TARGET_OS").as_deref() == Ok("android") {
        println!("cargo:rustc-link-lib=mediandk");
        // no std, so libc and libdl are linked by hand; a symbol left unresolved fails the build, not the game
        println!("cargo:rustc-link-lib=dl");
        println!("cargo:rustc-link-lib=c");
        println!("cargo:rustc-link-arg=-Wl,--no-undefined");
    }
}
