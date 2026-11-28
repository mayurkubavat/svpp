//! Build script compiling variadic `vpi_printf` / `vpi_mcd_printf` C shims and enabling dynamic VPI symbol export.

fn main() {
    println!("cargo:rerun-if-changed=c_src/vpi_varargs.c");
    println!("cargo:rerun-if-changed=include/vpi_user.h");

    cc::Build::new()
        .file("c_src/vpi_varargs.c")
        .flag_if_supported("-std=c11")
        .flag_if_supported("-Wall")
        .flag_if_supported("-Wextra")
        .compile("svrun_vpi_c");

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
