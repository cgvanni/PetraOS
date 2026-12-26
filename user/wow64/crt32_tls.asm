; crt32_tls.asm -- Defines the x86 absolute linker symbol __tls_array = 0x2C
; (offset of ThreadLocalStoragePointer in TEB32, referenced by FS:[__tls_array]
; when compiling __declspec(thread) variables on x86 MSVC).
.686p
.model flat

PUBLIC __tls_array
__tls_array EQU 2Ch

END
