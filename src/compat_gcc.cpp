// SEH filter used by the GCC __try1/__except1 macro emulation in compat_gcc.h.
// Returning 1 == EXCEPTION_EXECUTE_HANDLER: the __except1 block runs.
extern "C" int __cdecl mgw_seh_handler(void* rec, void* frame, void* ctx, void* disp) {
    (void)rec; (void)frame; (void)ctx; (void)disp;
    return 1;
}
