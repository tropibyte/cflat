# What C++ exceptions are called in WebAssembly. Normally the C++ runtime has this, but zig's doesn't.
	.globl	__cpp_exception
	.tagtype	__cpp_exception i32
__cpp_exception:
