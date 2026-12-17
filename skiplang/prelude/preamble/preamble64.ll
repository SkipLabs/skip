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
declare ptr @__cxa_begin_catch(ptr)
declare void @__cxa_end_catch()

; Awaitable

define void @SKIP_awaitableNotifyWaitersValueIsReady(ptr) {
  ret void
}

define void @SKIP_awaitableSyncOrThrow(ptr) {
  ret void
}

define void @SKIP_awaitableThrow(ptr, ptr) {
  ret void
}

; Obstack

@SKIP_obstack_head = external thread_local global ptr
@SKIP_obstack_end = external thread_local global ptr
declare noalias align 8 ptr @SKIP_Obstack_alloc_slow(i64) cold allocsize(0)

define linkonce_odr noalias align 8 ptr @SKIP_Obstack_alloc(i64 %size) inlinehint allocsize(0) {
entry:
  %sz_m1 = add i64 %size, -1
  %bad = icmp uge i64 %sz_m1, -8
  br i1 %bad, label %slow, label %fast_check
fast_check:
  %sz7 = add nuw i64 %size, 7
  %aligned = and i64 %sz7, -8
  %h = load ptr, ptr @SKIP_obstack_head, align 8
  %e = load ptr, ptr @SKIP_obstack_end, align 8
  %hi = ptrtoint ptr %h to i64
  %ei = ptrtoint ptr %e to i64
  %rem = sub i64 %ei, %hi
  %ok = icmp ugt i64 %rem, %aligned
  br i1 %ok, label %fast, label %slow
fast:
  %next = getelementptr inbounds i8, ptr %h, i64 %aligned
  store ptr %next, ptr @SKIP_obstack_head, align 8
  ret ptr %h
slow:
  %sres = tail call ptr @SKIP_Obstack_alloc_slow(i64 %size)
  ret ptr %sres
}

declare noalias align 8 ptr @SKIP_Obstack_calloc(i64) allocsize(0)
; Do not mark GC allocators `noalias`: conservative 64-bit stack scanning
; inspects every `alloc_bits`-recorded slot via its block base, so LLVM DSE
; must not eliminate a caller's vtable store while keeping field stores on
; non-escaping allocations (which could make a class slot look like a 0-length
; array with a bogus vtable at offset 8).
declare align 8 ptr @SKIP_gc_alloc_scan(i64) allocsize(0)
declare align 8 ptr @SKIP_gc_alloc_noscan(i64) allocsize(0)
declare align 8 ptr @SKIP_gc_calloc_scan(i64) allocsize(0)
declare align 8 ptr @SKIP_gc_calloc_noscan(i64) allocsize(0)
declare void @SKIP_gc_push_frame(ptr, i32) nounwind willreturn
declare void @SKIP_gc_pop_frame(ptr) nounwind willreturn
declare ptr @SKIP_gc_get_frame() nounwind willreturn
declare void @SKIP_gc_restore_frame(ptr) nounwind willreturn
declare void @SKIP_gc_set_exn_root(ptr) nounwind willreturn
declare void @SKIP_gc_enable() nounwind willreturn
declare void @SKIP_gc_collect()
declare void @SKIP_gc_collect_minor()
declare ptr @SKIP_gc_region_enter() nounwind willreturn
declare void @SKIP_gc_region_exit_void(ptr) nounwind willreturn
declare ptr @SKIP_gc_region_exit_ptr(ptr, ptr) nounwind willreturn
declare void @SKIP_gc_region_exit_ptrs(ptr, ptr, i32) nounwind willreturn
declare void @SKIP_gc_region_unwind(ptr) nounwind willreturn
declare void @SKIP_gc_write_barrier(ptr, ptr) nounwind willreturn
declare void @SKIP_gc_write_barrier_slow(ptr, ptr) cold nounwind willreturn
declare align 8 ptr @SKIP_gc_alloc_scan_slow(i64) cold allocsize(0)
declare align 8 ptr @SKIP_gc_alloc_noscan_slow(i64) cold allocsize(0)
declare align 8 ptr @SKIP_gc_calloc_scan_slow(i64) cold allocsize(0)
declare align 8 ptr @SKIP_gc_calloc_noscan_slow(i64) cold allocsize(0)

@sk_gc_scan_ptr = external thread_local global ptr
@sk_gc_scan_end = external thread_local global ptr
@sk_gc_noscan_ptr = external thread_local global ptr
@sk_gc_noscan_end = external thread_local global ptr
@sk_gc_young_scan_blk = external thread_local global i64

; Zero the first 16 bytes of every `alloc_bits`-recorded slot (matching
; `sk_gc_record_alloc` in `gc_heap.c`) so stale words in recycled nursery
; blocks never mimic an object header during conservative stack scanning.
define linkonce_odr align 8 ptr @SKIP_gc_alloc_scan_inl(i64 %size) inlinehint allocsize(0) {
entry:
  %ovf = icmp ugt i64 %size, -128
  br i1 %ovf, label %ovf_slow, label %align
align:
  %sz7 = add i64 %size, 7
  %aligned = and i64 %sz7, -8
  %lt24 = icmp ult i64 %aligned, 24
  %alloc_sz = select i1 %lt24, i64 24, i64 %aligned
  %p = load ptr, ptr @sk_gc_scan_ptr, align 8
  %e = load ptr, ptr @sk_gc_scan_end, align 8
  %pi = ptrtoint ptr %p to i64
  %ei = ptrtoint ptr %e to i64
  %rem = sub i64 %ei, %pi
  %ok = icmp uge i64 %rem, %alloc_sz
  br i1 %ok, label %fast, label %slow
fast:
  %next = getelementptr inbounds i8, ptr %p, i64 %alloc_sz
  store ptr %next, ptr @sk_gc_scan_ptr, align 8
  %blk_i = and i64 %pi, -65536
  %off = and i64 %pi, 65535
  %g = lshr i64 %off, 3
  %wi = lshr i64 %g, 6
  %bi = and i64 %g, 63
  %bit = shl nuw i64 1, %bi
  %blk = inttoptr i64 %blk_i to ptr
  %ab_base = getelementptr inbounds i8, ptr %blk, i64 1216
  %ab_ptr = getelementptr inbounds i64, ptr %ab_base, i64 %wi
  %old_ab = load i64, ptr %ab_ptr, align 8
  %new_ab = or i64 %old_ab, %bit
  store i64 %new_ab, ptr %ab_ptr, align 8
  store i64 0, ptr %p, align 8
  %p8 = getelementptr inbounds i8, ptr %p, i64 8
  store i64 0, ptr %p8, align 8
  ret ptr %p
slow:
  %res = tail call ptr @SKIP_gc_alloc_scan_slow(i64 %alloc_sz)
  ret ptr %res
ovf_slow:
  %ores = tail call ptr @SKIP_gc_alloc_scan_slow(i64 %size)
  ret ptr %ores
}

define linkonce_odr align 8 ptr @SKIP_gc_alloc_noscan_inl(i64 %size) inlinehint allocsize(0) {
entry:
  %ovf = icmp ugt i64 %size, -128
  br i1 %ovf, label %ovf_slow, label %align
align:
  %sz7 = add i64 %size, 7
  %aligned = and i64 %sz7, -8
  %lt24 = icmp ult i64 %aligned, 24
  %alloc_sz = select i1 %lt24, i64 24, i64 %aligned
  %p = load ptr, ptr @sk_gc_noscan_ptr, align 8
  %e = load ptr, ptr @sk_gc_noscan_end, align 8
  %pi = ptrtoint ptr %p to i64
  %ei = ptrtoint ptr %e to i64
  %rem = sub i64 %ei, %pi
  %ok = icmp uge i64 %rem, %alloc_sz
  br i1 %ok, label %fast, label %slow
fast:
  %next = getelementptr inbounds i8, ptr %p, i64 %alloc_sz
  store ptr %next, ptr @sk_gc_noscan_ptr, align 8
  %blk_i = and i64 %pi, -65536
  %off = and i64 %pi, 65535
  %g = lshr i64 %off, 3
  %wi = lshr i64 %g, 6
  %bi = and i64 %g, 63
  %bit = shl nuw i64 1, %bi
  %blk = inttoptr i64 %blk_i to ptr
  %ab_base = getelementptr inbounds i8, ptr %blk, i64 1216
  %ab_ptr = getelementptr inbounds i64, ptr %ab_base, i64 %wi
  %old_ab = load i64, ptr %ab_ptr, align 8
  %new_ab = or i64 %old_ab, %bit
  store i64 %new_ab, ptr %ab_ptr, align 8
  store i64 0, ptr %p, align 8
  %p8 = getelementptr inbounds i8, ptr %p, i64 8
  store i64 0, ptr %p8, align 8
  ret ptr %p
slow:
  %res = tail call ptr @SKIP_gc_alloc_noscan_slow(i64 %alloc_sz)
  ret ptr %res
ovf_slow:
  %ores = tail call ptr @SKIP_gc_alloc_noscan_slow(i64 %size)
  ret ptr %ores
}

define linkonce_odr void @SKIP_gc_set_alloc_bit_scan_inl(ptr %p) inlinehint nounwind willreturn {
entry:
  %cur = load ptr, ptr @sk_gc_scan_ptr, align 8
  %active = icmp ne ptr %cur, null
  br i1 %active, label %set, label %done
set:
  %pi = ptrtoint ptr %p to i64
  %blk_i = and i64 %pi, -65536
  %off = and i64 %pi, 65535
  %g = lshr i64 %off, 3
  %wi = lshr i64 %g, 6
  %bi = and i64 %g, 63
  %bit = shl nuw i64 1, %bi
  %blk = inttoptr i64 %blk_i to ptr
  %ab_base = getelementptr inbounds i8, ptr %blk, i64 1216
  %ab_ptr = getelementptr inbounds i64, ptr %ab_base, i64 %wi
  %old_ab = load i64, ptr %ab_ptr, align 8
  %new_ab = or i64 %old_ab, %bit
  store i64 %new_ab, ptr %ab_ptr, align 8
  store i64 0, ptr %p, align 8
  %p8 = getelementptr inbounds i8, ptr %p, i64 8
  store i64 0, ptr %p8, align 8
  ret void
done:
  ret void
}

define linkonce_odr void @SKIP_gc_set_alloc_bit_noscan_inl(ptr %p) inlinehint nounwind willreturn {
entry:
  %cur = load ptr, ptr @sk_gc_noscan_ptr, align 8
  %active = icmp ne ptr %cur, null
  br i1 %active, label %set, label %done
set:
  %pi = ptrtoint ptr %p to i64
  %blk_i = and i64 %pi, -65536
  %off = and i64 %pi, 65535
  %g = lshr i64 %off, 3
  %wi = lshr i64 %g, 6
  %bi = and i64 %g, 63
  %bit = shl nuw i64 1, %bi
  %blk = inttoptr i64 %blk_i to ptr
  %ab_base = getelementptr inbounds i8, ptr %blk, i64 1216
  %ab_ptr = getelementptr inbounds i64, ptr %ab_base, i64 %wi
  %old_ab = load i64, ptr %ab_ptr, align 8
  %new_ab = or i64 %old_ab, %bit
  store i64 %new_ab, ptr %ab_ptr, align 8
  store i64 0, ptr %p, align 8
  %p8 = getelementptr inbounds i8, ptr %p, i64 8
  store i64 0, ptr %p8, align 8
  ret void
done:
  ret void
}

define linkonce_odr void @SKIP_gc_set_alloc_bits_mask_scan_inl(ptr %base, i64 %rel_mask) inlinehint nounwind willreturn {
entry:
  %cur = load ptr, ptr @sk_gc_scan_ptr, align 8
  %active = icmp ne ptr %cur, null
  br i1 %active, label %set, label %done
set:
  %pi = ptrtoint ptr %base to i64
  %blk_i = and i64 %pi, -65536
  %off = and i64 %pi, 65535
  %g = lshr i64 %off, 3
  %wi = lshr i64 %g, 6
  %bi = and i64 %g, 63
  %lo_mask = shl i64 %rel_mask, %bi
  %blk = inttoptr i64 %blk_i to ptr
  %ab_base = getelementptr inbounds i8, ptr %blk, i64 1216
  %ab_ptr = getelementptr inbounds i64, ptr %ab_base, i64 %wi
  %old_lo = load i64, ptr %ab_ptr, align 8
  %new_lo = or i64 %old_lo, %lo_mask
  store i64 %new_lo, ptr %ab_ptr, align 8
  %zero_bi = icmp eq i64 %bi, 0
  br i1 %zero_bi, label %zero_check, label %chk_hi
chk_hi:
  %rshift = sub nuw nsw i64 64, %bi
  %hi_mask = lshr i64 %rel_mask, %rshift
  %has_hi = icmp ne i64 %hi_mask, 0
  br i1 %has_hi, label %set_hi, label %zero_check
set_hi:
  %wi1 = add nuw nsw i64 %wi, 1
  %ab_ptr1 = getelementptr inbounds i64, ptr %ab_base, i64 %wi1
  %old_hi = load i64, ptr %ab_ptr1, align 8
  %new_hi = or i64 %old_hi, %hi_mask
  store i64 %new_hi, ptr %ab_ptr1, align 8
  br label %zero_check
zero_check:
  %has_bits = icmp ne i64 %rel_mask, 0
  br i1 %has_bits, label %zero_loop, label %done
zero_loop:
  %m = phi i64 [ %rel_mask, %zero_check ], [ %m_next, %zero_loop ]
  %tz = call i64 @llvm.cttz.i64(i64 %m, i1 true)
  %byte_off = shl nuw nsw i64 %tz, 3
  %obj = getelementptr inbounds i8, ptr %base, i64 %byte_off
  store i64 0, ptr %obj, align 8
  %obj8 = getelementptr inbounds i8, ptr %obj, i64 8
  store i64 0, ptr %obj8, align 8
  %m_minus1 = add i64 %m, -1
  %m_next = and i64 %m, %m_minus1
  %more = icmp ne i64 %m_next, 0
  br i1 %more, label %zero_loop, label %done
done:
  ret void
}

define linkonce_odr void @SKIP_gc_set_alloc_bits_mask_noscan_inl(ptr %base, i64 %rel_mask) inlinehint nounwind willreturn {
entry:
  %cur = load ptr, ptr @sk_gc_noscan_ptr, align 8
  %active = icmp ne ptr %cur, null
  br i1 %active, label %set, label %done
set:
  %pi = ptrtoint ptr %base to i64
  %blk_i = and i64 %pi, -65536
  %off = and i64 %pi, 65535
  %g = lshr i64 %off, 3
  %wi = lshr i64 %g, 6
  %bi = and i64 %g, 63
  %lo_mask = shl i64 %rel_mask, %bi
  %blk = inttoptr i64 %blk_i to ptr
  %ab_base = getelementptr inbounds i8, ptr %blk, i64 1216
  %ab_ptr = getelementptr inbounds i64, ptr %ab_base, i64 %wi
  %old_lo = load i64, ptr %ab_ptr, align 8
  %new_lo = or i64 %old_lo, %lo_mask
  store i64 %new_lo, ptr %ab_ptr, align 8
  %zero_bi = icmp eq i64 %bi, 0
  br i1 %zero_bi, label %zero_check, label %chk_hi
chk_hi:
  %rshift = sub nuw nsw i64 64, %bi
  %hi_mask = lshr i64 %rel_mask, %rshift
  %has_hi = icmp ne i64 %hi_mask, 0
  br i1 %has_hi, label %set_hi, label %zero_check
set_hi:
  %wi1 = add nuw nsw i64 %wi, 1
  %ab_ptr1 = getelementptr inbounds i64, ptr %ab_base, i64 %wi1
  %old_hi = load i64, ptr %ab_ptr1, align 8
  %new_hi = or i64 %old_hi, %hi_mask
  store i64 %new_hi, ptr %ab_ptr1, align 8
  br label %zero_check
zero_check:
  %has_bits = icmp ne i64 %rel_mask, 0
  br i1 %has_bits, label %zero_loop, label %done
zero_loop:
  %m = phi i64 [ %rel_mask, %zero_check ], [ %m_next, %zero_loop ]
  %tz = call i64 @llvm.cttz.i64(i64 %m, i1 true)
  %byte_off = shl nuw nsw i64 %tz, 3
  %obj = getelementptr inbounds i8, ptr %base, i64 %byte_off
  store i64 0, ptr %obj, align 8
  %obj8 = getelementptr inbounds i8, ptr %obj, i64 8
  store i64 0, ptr %obj8, align 8
  %m_minus1 = add i64 %m, -1
  %m_next = and i64 %m, %m_minus1
  %more = icmp ne i64 %m_next, 0
  br i1 %more, label %zero_loop, label %done
done:
  ret void
}

define linkonce_odr align 8 ptr @SKIP_gc_calloc_scan_inl(i64 %size) inlinehint allocsize(0) {
entry:
  %ovf = icmp ugt i64 %size, -128
  br i1 %ovf, label %ovf_slow, label %align
align:
  %sz7 = add i64 %size, 7
  %aligned = and i64 %sz7, -8
  %lt24 = icmp ult i64 %aligned, 24
  %alloc_sz = select i1 %lt24, i64 24, i64 %aligned
  %p = load ptr, ptr @sk_gc_scan_ptr, align 8
  %e = load ptr, ptr @sk_gc_scan_end, align 8
  %pi = ptrtoint ptr %p to i64
  %ei = ptrtoint ptr %e to i64
  %rem = sub i64 %ei, %pi
  %ok = icmp uge i64 %rem, %alloc_sz
  br i1 %ok, label %fast, label %slow
fast:
  %next = getelementptr inbounds i8, ptr %p, i64 %alloc_sz
  store ptr %next, ptr @sk_gc_scan_ptr, align 8
  %blk_i = and i64 %pi, -65536
  %off = and i64 %pi, 65535
  %g = lshr i64 %off, 3
  %wi = lshr i64 %g, 6
  %bi = and i64 %g, 63
  %bit = shl nuw i64 1, %bi
  %blk = inttoptr i64 %blk_i to ptr
  %ab_base = getelementptr inbounds i8, ptr %blk, i64 1216
  %ab_ptr = getelementptr inbounds i64, ptr %ab_base, i64 %wi
  %old_ab = load i64, ptr %ab_ptr, align 8
  %new_ab = or i64 %old_ab, %bit
  store i64 %new_ab, ptr %ab_ptr, align 8
  call void @llvm.memset.p0.i64(ptr align 8 %p, i8 0, i64 %alloc_sz, i1 false)
  ret ptr %p
slow:
  %res = tail call ptr @SKIP_gc_calloc_scan_slow(i64 %alloc_sz)
  ret ptr %res
ovf_slow:
  %ores = tail call ptr @SKIP_gc_calloc_scan_slow(i64 %size)
  ret ptr %ores
}

define linkonce_odr align 8 ptr @SKIP_gc_calloc_noscan_inl(i64 %size) inlinehint allocsize(0) {
entry:
  %ovf = icmp ugt i64 %size, -128
  br i1 %ovf, label %ovf_slow, label %align
align:
  %sz7 = add i64 %size, 7
  %aligned = and i64 %sz7, -8
  %lt24 = icmp ult i64 %aligned, 24
  %alloc_sz = select i1 %lt24, i64 24, i64 %aligned
  %p = load ptr, ptr @sk_gc_noscan_ptr, align 8
  %e = load ptr, ptr @sk_gc_noscan_end, align 8
  %pi = ptrtoint ptr %p to i64
  %ei = ptrtoint ptr %e to i64
  %rem = sub i64 %ei, %pi
  %ok = icmp uge i64 %rem, %alloc_sz
  br i1 %ok, label %fast, label %slow
fast:
  %next = getelementptr inbounds i8, ptr %p, i64 %alloc_sz
  store ptr %next, ptr @sk_gc_noscan_ptr, align 8
  %blk_i = and i64 %pi, -65536
  %off = and i64 %pi, 65535
  %g = lshr i64 %off, 3
  %wi = lshr i64 %g, 6
  %bi = and i64 %g, 63
  %bit = shl nuw i64 1, %bi
  %blk = inttoptr i64 %blk_i to ptr
  %ab_base = getelementptr inbounds i8, ptr %blk, i64 1216
  %ab_ptr = getelementptr inbounds i64, ptr %ab_base, i64 %wi
  %old_ab = load i64, ptr %ab_ptr, align 8
  %new_ab = or i64 %old_ab, %bit
  store i64 %new_ab, ptr %ab_ptr, align 8
  call void @llvm.memset.p0.i64(ptr align 8 %p, i8 0, i64 %alloc_sz, i1 false)
  ret ptr %p
slow:
  %res = tail call ptr @SKIP_gc_calloc_noscan_slow(i64 %alloc_sz)
  ret ptr %res
ovf_slow:
  %ores = tail call ptr @SKIP_gc_calloc_noscan_slow(i64 %size)
  ret ptr %ores
}

define linkonce_odr void @SKIP_gc_write_barrier_inl(ptr %owner, ptr %val) inlinehint nounwind willreturn {
entry:
  %vi = ptrtoint ptr %val to i64
  %vnull = icmp eq i64 %vi, 0
  %vodd_bits = and i64 %vi, 1
  %vodd = icmp ne i64 %vodd_bits, 0
  %vskip = or i1 %vnull, %vodd
  br i1 %vskip, label %done, label %chk
chk:
  %oi = ptrtoint ptr %owner to i64
  %base = and i64 %oi, -65536
  %yblk = load i64, ptr @sk_gc_young_scan_blk, align 8
  %ynz = icmp ne i64 %yblk, 0
  %eq = icmp eq i64 %base, %yblk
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
declare noalias align 8 ptr @SKIP_Obstack_shallowClone(i64, ptr readonly captures(none) nonnull)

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

declare i32 @memcmp(ptr captures(none) readonly, ptr captures(none) readonly, i64) memory(argmem: read) willreturn nounwind
declare noalias align 8 ptr @SKIP_String_concat2(ptr readonly captures(none), ptr readonly captures(none)) willreturn
declare i64 @SKIP_String_cmp(ptr captures(none), ptr captures(none)) memory(argmem: read) willreturn nounwind
declare align 8 ptr @SKIP_Float_toString(double)

; On SKIP64 (little-endian), sk_string_t precedes the string data pointer with
; { uint32_t hash @ -8, uint32_t size @ -4 } (8-byte aligned).
define linkonce_odr i64 @SKIP_String_hash(ptr captures(none) %s) inlinehint memory(argmem: read) willreturn nounwind {
  %p = getelementptr inbounds i8, ptr %s, i64 -8
  %h32 = load i32, ptr %p, align 8
  %h = zext i32 %h32 to i64
  ret i64 %h
}

define linkonce_odr i32 @SKIP_String_byteSize(ptr captures(none) %s) inlinehint memory(argmem: read) willreturn nounwind {
  %p = getelementptr inbounds i8, ptr %s, i64 -4
  %sz = load i32, ptr %p, align 4
  ret i32 %sz
}

define linkonce_odr zeroext i8 @SKIP_String_getByte(ptr captures(none) %s, i64 %i) inlinehint memory(argmem: read) willreturn nounwind {
  %p = getelementptr inbounds i8, ptr %s, i64 %i
  %b = load i8, ptr %p, align 1
  ret i8 %b
}

define linkonce_odr i1 @SKIP_String_eq(ptr captures(none) %0, ptr captures(none) %1) inlinehint nounwind willreturn memory(argmem: read) {
entry:
  %same = icmp eq ptr %0, %1
  br i1 %same, label %ret_true, label %check_hdr
check_hdr:
  %h0p = getelementptr inbounds i8, ptr %0, i64 -8
  %h1p = getelementptr inbounds i8, ptr %1, i64 -8
  %h0 = load i64, ptr %h0p, align 8
  %h1 = load i64, ptr %h1p, align 8
  %hdr_eq = icmp eq i64 %h0, %h1
  br i1 %hdr_eq, label %check_bytes, label %ret_false
check_bytes:
  %sz = lshr i64 %h0, 32
  %empty = icmp eq i64 %sz, 0
  br i1 %empty, label %ret_true, label %cmp_bytes
cmp_bytes:
  %cmp = tail call i32 @memcmp(ptr %0, ptr %1, i64 %sz)
  %eq = icmp eq i32 %cmp, 0
  ret i1 %eq
ret_true:
  ret i1 true
ret_false:
  ret i1 false
}


; Exception

@_ZTIN4skip13SkipExceptionE = external constant { ptr, ptr, ptr }, align 8

declare void @SKIP_saveExn(ptr) nounwind willreturn memory(write, argmem: none) nofree

define void @SKIP_etry(ptr %f.0, ptr %onError.1) unnamed_addr uwtable personality ptr @__gxx_personality_v0 {
b0.entry:
  %gcframe.saved = call ptr @SKIP_gc_get_frame()
  %r20 = getelementptr inbounds i8, ptr %f.0, i64 -8
  %r2 = load ptr, ptr %r20, align 8
  %r22 = getelementptr inbounds i8, ptr %r2, i64 0
  %r3 = load ptr, ptr %r22, align 8
  invoke void %r3(ptr %f.0) to label %b6.exit unwind label %b1.rawcatch_5
b1.rawcatch_5:
  %excpair.25 = landingpad { ptr, i32 }
          catch ptr @_ZTIN4skip13SkipExceptionE
  %caught_type_id.26 = extractvalue { ptr, i32 } %excpair.25, 1
  %expected_type_id.27 = tail call i32 @llvm.eh.typeid.for(ptr nonnull @_ZTIN4skip13SkipExceptionE) nounwind
  %eq_type_id.28 = icmp eq i32 %caught_type_id.26, %expected_type_id.27
  br i1 %eq_type_id.28, label %catch.29, label %no_catch.30
no_catch.30:
  resume { ptr, i32 } %excpair.25
catch.29:
  call void @SKIP_gc_restore_frame(ptr %gcframe.saved)
  %r31 = extractvalue { ptr, i32 } %excpair.25, 0
  %cpp_exc.32 = tail call ptr @__cxa_begin_catch(ptr %r31) nounwind
  %exc_field_addr1.33 = getelementptr inbounds i8, ptr %cpp_exc.32, i64 8
  %r8 = load ptr, ptr %exc_field_addr1.33, align 8
  tail call void @__cxa_end_catch()
  br label %b2.record_exc_5
b2.record_exc_5:
  tail call void @SKIP_saveExn(ptr %r8)
  %r35 = getelementptr inbounds i8, ptr %onError.1, i64 -8
  %r6 = load ptr, ptr %r35, align 8
  %r37 = getelementptr inbounds i8, ptr %r6, i64 0
  %r9 = load ptr, ptr %r37, align 8
  tail call void %r9(ptr %onError.1)
  ret void
b6.exit:
  ret void
}
