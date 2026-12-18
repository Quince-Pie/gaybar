fn main() {
    cxx_build::bridge("src/ffi.rs")
        .include("../../..")
        .std("c++20")
        .define("NDEBUG", None)
        .define("SK_RELEASE", None)
        .compile("fontations-cxx");
    println!("cargo:rerun-if-changed=src");
    println!("cargo:rerun-if-changed=../../../include");
}
