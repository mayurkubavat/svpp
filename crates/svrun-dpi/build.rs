//! Build script compiling the IEEE 1800-2023 `svdpi.h` C helper and `libffi` call bridge.

fn main() {
    println!("cargo:rerun-if-changed=include/svdpi.h");
    println!("cargo:rerun-if-changed=c_src/svdpi_runtime.c");

    let mut build = cc::Build::new();
    build
        .file("c_src/svdpi_runtime.c")
        .include("include")
        .flag_if_supported("-std=c11")
        .flag_if_supported("-Wall")
        .flag_if_supported("-Wextra");

    #[cfg(target_os = "macos")]
    {
        build.define("SVRUN_DPI_MACOS", "1");
    }

    build.compile("svrun_dpi_c");

    println!("cargo:rustc-link-lib=ffi");
    #[cfg(target_os = "macos")]
    {
        println!("cargo:rustc-link-arg=-Wl,-export_dynamic");
    }
    #[cfg(target_os = "linux")]
    {
        println!("cargo:rustc-link-lib=dl");
        println!("cargo:rustc-link-arg=-Wl,-export-dynamic");
    }
}
