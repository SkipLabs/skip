; `target datalayout` and `target triple` are emitted by skc
; (AsmOutput.rewritePreambleTarget) for the configured `--target`.

declare void @SKIP_print_last_exception_stack_trace_and_exit(ptr) noreturn cold
; Called by assertions that only a development build keeps.
declare void @SKIP_print_stack_trace()
declare void @SKIP_throw(ptr) noreturn cold
declare void @SKIP_unreachableMethodCall(ptr, ptr) noreturn cold
declare void @SKIP_unreachableWithExplanation(ptr) noreturn cold
declare ptr @SKIP_intern(ptr)
declare ptr @SKIP_intern_named_const(ptr, i64, i64)
declare ptr @SKIP_intern_named_const_slot(ptr, ptr, i64, i64)
declare ptr @SKIP_intern_const(ptr, ptr)
declare void @SKIP_register_const_slot(ptr)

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
declare noalias align 4 ptr @SKIP_Obstack_alloc(i32) allocsize(0)
declare noalias align 4 ptr @SKIP_Obstack_calloc(i32) allocsize(0)
declare noalias align 4 ptr @SKIP_gc_alloc_scan(i32) allocsize(0)
declare noalias align 4 ptr @SKIP_gc_alloc_noscan(i32) allocsize(0)
declare noalias align 4 ptr @SKIP_gc_calloc_scan(i32) allocsize(0)
declare noalias align 4 ptr @SKIP_gc_calloc_noscan(i32) allocsize(0)
declare void @SKIP_gc_push_frame(ptr, i32) nounwind willreturn
declare void @SKIP_gc_pop_frame(ptr) nounwind willreturn
declare ptr @SKIP_gc_get_frame() nounwind willreturn
declare void @SKIP_gc_restore_frame(ptr) nounwind willreturn
declare void @SKIP_gc_set_exn_root(ptr) nounwind willreturn
declare void @SKIP_gc_enable() nounwind willreturn
declare void @SKIP_gc_collect()
declare void @SKIP_gc_collect_minor()
declare ptr @SKIP_gc_region_enter() nounwind willreturn
declare void @SKIP_gc_region_exit_void(ptr) willreturn
declare ptr @SKIP_gc_region_exit_ptr(ptr, ptr) willreturn
declare void @SKIP_gc_region_exit_ptrs(ptr, ptr, i32) willreturn
declare void @SKIP_gc_region_unwind(ptr) nounwind willreturn
declare void @SKIP_gc_pin_all_push() nounwind willreturn
declare void @SKIP_gc_pin_all_pop() nounwind willreturn
declare void @SKIP_gc_write_barrier(ptr, ptr) willreturn
declare void @SKIP_gc_write_barrier_slow(ptr, ptr) cold willreturn
declare noalias align 4 ptr @SKIP_gc_alloc_scan_slow(i32) cold allocsize(0)
declare noalias align 4 ptr @SKIP_gc_alloc_noscan_slow(i32) cold allocsize(0)
declare noalias align 4 ptr @SKIP_gc_calloc_scan_slow(i32) cold allocsize(0)
declare noalias align 4 ptr @SKIP_gc_calloc_noscan_slow(i32) cold allocsize(0)

@sk_gc_stack_top = external global ptr
@sk_gc_scan_ptr = external global ptr
@sk_gc_scan_end = external global ptr
@sk_gc_noscan_ptr = external global ptr
@sk_gc_noscan_end = external global ptr
@sk_gc_young_scan_blk = external global i32

define linkonce_odr void @SKIP_gc_push_frame_inl(ptr %frame, i32 %count) alwaysinline nounwind willreturn {
  %top = load ptr, ptr @sk_gc_stack_top, align 4
  store ptr %top, ptr %frame, align 4
  %cnt_ptr = getelementptr inbounds i8, ptr %frame, i32 4
  store i32 %count, ptr %cnt_ptr, align 4
  %res_ptr = getelementptr inbounds i8, ptr %frame, i32 8
  store i32 0, ptr %res_ptr, align 4
  store ptr %frame, ptr @sk_gc_stack_top, align 4
  ret void
}

define linkonce_odr void @SKIP_gc_pop_frame_inl(ptr %frame) alwaysinline nounwind willreturn {
  %prev = load ptr, ptr %frame, align 4
  store ptr %prev, ptr @sk_gc_stack_top, align 4
  ret void
}

define linkonce_odr noalias align 4 ptr @SKIP_gc_alloc_scan_inl(i32 %size) inlinehint allocsize(0) {
entry:
  %ovf = icmp ugt i32 %size, -8
  br i1 %ovf, label %ovf_slow, label %align
align:
  %sz7 = add i32 %size, 7
  %aligned = and i32 %sz7, -8
  %lt24 = icmp ult i32 %aligned, 24
  %alloc_sz = select i1 %lt24, i32 24, i32 %aligned
  %p = load ptr, ptr @sk_gc_scan_ptr, align 4
  %e = load ptr, ptr @sk_gc_scan_end, align 4
  %pi = ptrtoint ptr %p to i32
  %ei = ptrtoint ptr %e to i32
  %rem = sub i32 %ei, %pi
  %ok = icmp uge i32 %rem, %alloc_sz
  br i1 %ok, label %fast, label %slow
fast:
  %next = getelementptr inbounds i8, ptr %p, i32 %alloc_sz
  store ptr %next, ptr @sk_gc_scan_ptr, align 4
  ret ptr %p
slow:
  %res = tail call ptr @SKIP_gc_alloc_scan_slow(i32 %alloc_sz)
  ret ptr %res
ovf_slow:
  %ores = tail call ptr @SKIP_gc_alloc_scan_slow(i32 %size)
  ret ptr %ores
}

define linkonce_odr noalias align 4 ptr @SKIP_gc_alloc_noscan_inl(i32 %size) inlinehint allocsize(0) {
entry:
  %ovf = icmp ugt i32 %size, -8
  br i1 %ovf, label %ovf_slow, label %align
align:
  %sz7 = add i32 %size, 7
  %aligned = and i32 %sz7, -8
  %lt24 = icmp ult i32 %aligned, 24
  %alloc_sz = select i1 %lt24, i32 24, i32 %aligned
  %p = load ptr, ptr @sk_gc_noscan_ptr, align 4
  %e = load ptr, ptr @sk_gc_noscan_end, align 4
  %pi = ptrtoint ptr %p to i32
  %ei = ptrtoint ptr %e to i32
  %rem = sub i32 %ei, %pi
  %ok = icmp uge i32 %rem, %alloc_sz
  br i1 %ok, label %fast, label %slow
fast:
  %next = getelementptr inbounds i8, ptr %p, i32 %alloc_sz
  store ptr %next, ptr @sk_gc_noscan_ptr, align 4
  ret ptr %p
slow:
  %res = tail call ptr @SKIP_gc_alloc_noscan_slow(i32 %alloc_sz)
  ret ptr %res
ovf_slow:
  %ores = tail call ptr @SKIP_gc_alloc_noscan_slow(i32 %size)
  ret ptr %ores
}

define linkonce_odr noalias align 4 ptr @SKIP_gc_calloc_scan_inl(i32 %size) inlinehint allocsize(0) {
entry:
  %ovf = icmp ugt i32 %size, -8
  br i1 %ovf, label %ovf_slow, label %align
align:
  %sz7 = add i32 %size, 7
  %aligned = and i32 %sz7, -8
  %lt24 = icmp ult i32 %aligned, 24
  %alloc_sz = select i1 %lt24, i32 24, i32 %aligned
  %p = load ptr, ptr @sk_gc_scan_ptr, align 4
  %e = load ptr, ptr @sk_gc_scan_end, align 4
  %pi = ptrtoint ptr %p to i32
  %ei = ptrtoint ptr %e to i32
  %rem = sub i32 %ei, %pi
  %ok = icmp uge i32 %rem, %alloc_sz
  br i1 %ok, label %fast, label %slow
fast:
  %next = getelementptr inbounds i8, ptr %p, i32 %alloc_sz
  store ptr %next, ptr @sk_gc_scan_ptr, align 4
  %alloc_sz64 = zext i32 %alloc_sz to i64
  call void @llvm.memset.p0.i64(ptr align 4 %p, i8 0, i64 %alloc_sz64, i1 false)
  ret ptr %p
slow:
  %res = tail call ptr @SKIP_gc_calloc_scan_slow(i32 %alloc_sz)
  ret ptr %res
ovf_slow:
  %ores = tail call ptr @SKIP_gc_calloc_scan_slow(i32 %size)
  ret ptr %ores
}

define linkonce_odr noalias align 4 ptr @SKIP_gc_calloc_noscan_inl(i32 %size) inlinehint allocsize(0) {
entry:
  %ovf = icmp ugt i32 %size, -8
  br i1 %ovf, label %ovf_slow, label %align
align:
  %sz7 = add i32 %size, 7
  %aligned = and i32 %sz7, -8
  %lt24 = icmp ult i32 %aligned, 24
  %alloc_sz = select i1 %lt24, i32 24, i32 %aligned
  %p = load ptr, ptr @sk_gc_noscan_ptr, align 4
  %e = load ptr, ptr @sk_gc_noscan_end, align 4
  %pi = ptrtoint ptr %p to i32
  %ei = ptrtoint ptr %e to i32
  %rem = sub i32 %ei, %pi
  %ok = icmp uge i32 %rem, %alloc_sz
  br i1 %ok, label %fast, label %slow
fast:
  %next = getelementptr inbounds i8, ptr %p, i32 %alloc_sz
  store ptr %next, ptr @sk_gc_noscan_ptr, align 4
  %alloc_sz64 = zext i32 %alloc_sz to i64
  call void @llvm.memset.p0.i64(ptr align 4 %p, i8 0, i64 %alloc_sz64, i1 false)
  ret ptr %p
slow:
  %res = tail call ptr @SKIP_gc_calloc_noscan_slow(i32 %alloc_sz)
  ret ptr %res
ovf_slow:
  %ores = tail call ptr @SKIP_gc_calloc_noscan_slow(i32 %size)
  ret ptr %ores
}

define linkonce_odr void @SKIP_gc_write_barrier_inl(ptr %owner, ptr %val) inlinehint willreturn {
entry:
  %vnull = icmp eq ptr %val, null
  br i1 %vnull, label %done, label %chk
chk:
  %oi = ptrtoint ptr %owner to i32
  %base = and i32 %oi, -65536
  %yblk = load i32, ptr @sk_gc_young_scan_blk, align 4
  %ynz = icmp ne i32 %yblk, 0
  %eq = icmp eq i32 %base, %yblk
  %is_young = and i1 %ynz, %eq
  br i1 %is_young, label %done, label %slow
slow:
  tail call void @SKIP_gc_write_barrier_slow(ptr %owner, ptr %val)
  ret void
done:
  ret void
}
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
declare noalias align 4 ptr @SKIP_Obstack_shallowClone(i32, ptr readonly captures(none) nonnull)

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

declare noalias align 8 ptr @SKIP_String_concat2(ptr readonly captures(none), ptr readonly captures(none)) willreturn
declare i64 @SKIP_String_cmp(ptr captures(none), ptr captures(none)) memory(argmem: read) willreturn nounwind
declare i64 @SKIP_String_hash(ptr captures(none)) memory(argmem: read) willreturn nounwind
declare align 8 ptr @SKIP_Float_toString(double)

; On SKIP32 (wasm32, little-endian), sk_string_t precedes the string data
; pointer with { uint32_t size @ -8, uint32_t hash @ -4 } -- the reverse of
; SKIP64, so the tagged hash (bit 1 always set) sits in the obj-4 slot that
; SKIP_is_string reads as the vtable pointer (runtime.h sk_string_t;
; Emit.sk stringSizeOffset/stringHashOffset). Heap string data pointers are
; only 4-byte aligned on wasm32, so the 8-byte header is read as one i64 load
; with align 4 -- the same load Emit.sk emits for StringSwitch -- yielding
; hash << 32 | size. Equal content implies equal size and hash (the header
; hash is a deterministic function of size + bytes), so a header mismatch
; proves inequality; a header match falls through to the unchanged
; SKIP_String_cmp path, which still byte-compares (hash collisions are
; possible). The wasm32 runtime's memcmp (memory.c) is a signed byte loop
; measured ~17-25% slower than SKIP_String_cmp's loop for full equal scans
; under V8, so unlike preamble64.ll the fallthrough keeps SKIP_String_cmp.
define i1 @SKIP_String_eq(ptr captures(none) %0, ptr captures(none) %1) nounwind willreturn memory(argmem: read) {
entry:
  %same = icmp eq ptr %0, %1
  br i1 %same, label %ret_true, label %check_hdr
check_hdr:
  %h0p = getelementptr inbounds i8, ptr %0, i32 -8
  %h1p = getelementptr inbounds i8, ptr %1, i32 -8
  %h0 = load i64, ptr %h0p, align 4
  %h1 = load i64, ptr %h1p, align 4
  %hdr_eq = icmp eq i64 %h0, %h1
  br i1 %hdr_eq, label %cmp_bytes, label %ret_false
cmp_bytes:
  %c = tail call i64 @SKIP_String_cmp(ptr %0, ptr %1)
  %eq = icmp eq i64 %c, 0
  ret i1 %eq
ret_true:
  ret i1 true
ret_false:
  ret i1 false
}


; Exception

@_ZTIN4skip13SkipExceptionE = external constant { ptr, ptr, ptr }, align 8

declare void @SKIP_saveExn(ptr) nounwind willreturn memory(write, argmem: none) nofree

define void @SKIP_etry(ptr %f.0, ptr %onError.1) unnamed_addr uwtable personality ptr @__gxx_wasm_personality_v0 {
b0.entry:
  %gcframe = alloca { ptr, i32, i32, [1 x ptr] }, align 4
  %root0 = getelementptr inbounds i8, ptr %gcframe, i32 12
  store ptr %onError.1, ptr %root0, align 4
  call void @SKIP_gc_push_frame_inl(ptr %gcframe, i32 1)
  %r20 = getelementptr inbounds i8, ptr %f.0, i32 -4
  %r2 = load ptr, ptr %r20, align 4
  %r22 = getelementptr inbounds i8, ptr %r2, i32 0
  %r3 = load ptr, ptr %r22, align 4
  invoke void %r3(ptr %f.0) to label %b6.exit unwind label %b1.rawcatch
b1.rawcatch:
  %cs = catchswitch within none [label %catch] unwind to caller
catch:
  %cp = catchpad within %cs [ptr null]
  %r8 = call ptr @llvm.wasm.get.exception(token %cp)
  catchret from %cp to label %b2.record_exc
b2.record_exc:
  %gcframe.saved = load ptr, ptr %gcframe, align 4
  call void @SKIP_gc_restore_frame(ptr %gcframe.saved)
  call void @SKIP_saveExn(ptr %r8)
  %r35 = getelementptr inbounds i8, ptr %onError.1, i32 -4
  %r6 = load ptr, ptr %r35, align 4
  %r37 = getelementptr inbounds i8, ptr %r6, i32 0
  %r9 = load ptr, ptr %r37, align 4
  call void %r9(ptr %onError.1)
  ret void
b6.exit:
  call void @SKIP_gc_pop_frame_inl(ptr %gcframe)
  ret void
}
