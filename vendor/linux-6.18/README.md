# Linux io_uring ABI

`io_uring.h` is copied verbatim from the supplied Linux 6.18.60 tree at
`f45ed76d6791cf72ff1265ee93511175bbbc2f18`, path
`include/uapi/linux/io_uring.h`. Preserve its SPDX license and syscall exception.
This pins the interface without packaging the entire kernel source in the bar.
The remaining Linux scalar types come from the build toolchain's system headers.
