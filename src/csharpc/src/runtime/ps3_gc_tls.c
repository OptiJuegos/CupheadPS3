#if defined(CSHARPC_TARGET_PS3)

// Keep this object first in the PPU link. The PS3 ELFv1 TLS template is addressed from r13;
// the anchor is deliberately the first initialized .tdata byte so [anchor, anchor + PT_TLS.p_memsz)
// describes the complete per-thread static TLS block for conservative root scanning.
_Thread_local unsigned char csrt_ps3_gc_tls_anchor
    __attribute__((section(".tdata"), used, visibility("default"), tls_model("local-exec"))) = 0xA5;

#endif
