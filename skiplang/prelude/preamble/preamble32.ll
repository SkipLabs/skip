; `target datalayout` and `target triple` are emitted by skc
; (AsmOutput.rewritePreambleTarget) for the configured `--target`.

declare void @SKIP_print_last_exception_stack_trace_and_exit(ptr) noreturn cold
declare void @SKIP_throw(ptr) noreturn cold
declare void @SKIP_unreachableMethodCall(ptr, ptr) noreturn cold
declare void @SKIP_unreachableWithExplanation(ptr) noreturn cold
declare ptr @SKIP_intern(ptr)

; LLVM intrinsics

declare void @llvm.lifetime.start(i64 immarg, ptr nocapture)
declare void @llvm.lifetime.end(i64 immarg, ptr nocapture)

declare void @llvm.memcpy.p0.p0.i64(ptr noalias captures(none) writeonly, ptr noalias captures(none) readonly, i64, i1 immarg)
declare void @llvm.memset.p0.i64(ptr captures(none) writeonly, i8, i64, i1 immarg)

declare i32 @llvm.eh.typeid.for(ptr)

declare i64 @llvm.ctlz.i64(i64, i1)
declare i64 @llvm.cttz.i64(i64, i1)
declare i64 @llvm.ctpop.i64(i64)
declare i128 @llvm.ctlz.i128(i128, i1)
declare i128 @llvm.cttz.i128(i128, i1)
declare i128 @llvm.ctpop.i128(i128)
declare double @nextafter(double, double)

declare i32 @__gxx_personality_v0(...)
declare i32 @__gxx_wasm_personality_v0(...)
declare ptr @llvm.wasm.get.exception(token)
declare void @llvm.wasm.throw(i32, ptr) noreturn
declare ptr @__cxa_begin_catch(ptr)
declare void @__cxa_end_catch()

; Obstack

; On 32-bit, offsetof(sk_obstack_t, user_data) == 20 (4 mod 8) and sk_malloc
; uses 4-byte minimum alignment, so returned pointers are align 4 (not align 8).
declare noalias align 4 ptr @SKIP_Obstack_alloc(i32) allocsize(0) memory(inaccessiblemem: readwrite) nofree
declare noalias align 4 ptr @SKIP_Obstack_calloc(i32) allocsize(0) memory(inaccessiblemem: readwrite) nofree
define linkonce_odr void @SKIP_Obstack_vectorUnsafeSet(ptr %arr, ptr %x) alwaysinline nounwind uwtable {
  store ptr %x, ptr %arr
  ret void
}
; WARNING: SKIP_Obstack_collect{,0,1} are the moving-GC relocation hooks
; (emitted by LowerLocalGC in gc.sk with mayRelocatePointers). Their C bodies
; are no-ops today (obstack.c / runtime.c: the collector is disabled), so only
; `nounwind willreturn` are sound. When the moving collector is re-enabled they
; will READ/WRITE relocated pointers and may OOM-throw -- at which point
; `nounwind` becomes a SILENT MISCOMPILE. Revisit these attributes (drop
; nounwind; do NOT add memory()/nofree/captures) together with any GC
; re-enablement.
declare void @SKIP_Obstack_collect0(ptr) nounwind willreturn
declare ptr @SKIP_Obstack_collect1(ptr, ptr) nounwind willreturn
declare void @SKIP_Obstack_collect(ptr, ptr, i64) nounwind willreturn
declare noalias align 4 ptr @SKIP_Obstack_shallowClone(i32, ptr readonly captures(none) nonnull) nofree

define void @SKIP_Obstack_inl_collect(ptr, ptr, i64) alwaysinline nounwind uwtable {
  ret void
}

define ptr @SKIP_Obstack_note_inl() alwaysinline nounwind uwtable {
  ret ptr null
}

define void @SKIP_Obstack_inl_collect0(ptr) alwaysinline nounwind uwtable {
  ret void
}

define ptr @SKIP_Obstack_inl_collect1(ptr, ptr) alwaysinline nounwind uwtable {
  ret ptr %1
}

define void @SKIP_Obstack_store(ptr %obj, ptr %val) alwaysinline nounwind uwtable {
  store ptr %val, ptr %obj
  ret void
}

; String

declare noalias align 8 ptr @SKIP_String_concat2(ptr readonly captures(none), ptr readonly captures(none)) nofree willreturn
declare i64 @SKIP_String_cmp(ptr captures(none), ptr captures(none)) memory(argmem: read) willreturn nounwind
declare i64 @SKIP_String_hash(ptr captures(none)) memory(argmem: read) willreturn nounwind
declare align 8 ptr @SKIP_Float_toString(double) nofree

define i1 @SKIP_String_eq(ptr captures(none) %0, ptr captures(none) %1) nounwind willreturn memory(argmem: read) {
  %3 = call i64 @SKIP_String_cmp(ptr %0, ptr %1)
  %4 = icmp eq i64 %3, 0
  ret i1 %4
}


; Exception

@_ZTIN4skip13SkipExceptionE = external constant { ptr, ptr, ptr }, align 8

declare void @SKIP_saveExn(ptr) nounwind willreturn memory(write, argmem: none) nofree
declare void @SKIP_etry(ptr, ptr)
