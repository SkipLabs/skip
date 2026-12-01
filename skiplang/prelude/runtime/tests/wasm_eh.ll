; Regression test for standardized Wasm exception handling (`try_table`) using
; the exact LLVM IR shape emitted by `AsmOutput.sk` for `wasm32` targets.
target triple = "wasm32-unknown-unknown"

declare i32 @__gxx_wasm_personality_v0(...)
declare ptr @llvm.wasm.get.exception(token)
declare void @llvm.wasm.throw(i32, ptr) noreturn

define void @wasm_eh_throw(ptr %exc) {
  call void @llvm.wasm.throw(i32 0, ptr %exc)
  unreachable
}

define ptr @wasm_eh_try_catch(ptr %exc) personality ptr @__gxx_wasm_personality_v0 {
entry:
  invoke void @wasm_eh_throw(ptr %exc)
          to label %normal unwind label %rawcatch

normal:
  ret ptr null

rawcatch:
  %cs = catchswitch within none [label %catch] unwind to caller

catch:
  %cp = catchpad within %cs [ptr null]
  %caught = call ptr @llvm.wasm.get.exception(token %cp)
  catchret from %cp to label %done

done:
  ret ptr %caught
}

define ptr @wasm_eh_nested_rethrow(ptr %outer_exc, ptr %inner_exc) personality ptr @__gxx_wasm_personality_v0 {
entry:
  invoke void @wasm_eh_throw(ptr %outer_exc)
          to label %normal unwind label %outer_rawcatch

normal:
  ret ptr null

outer_rawcatch:
  %cs_outer = catchswitch within none [label %outer_catch] unwind to caller

outer_catch:
  %cp_outer = catchpad within %cs_outer [ptr null]
  %caught_outer = call ptr @llvm.wasm.get.exception(token %cp_outer)
  catchret from %cp_outer to label %outer_handler

outer_handler:
  ; Run a nested try/catch that throws and catches %inner_exc, then rethrow %caught_outer.
  %inner_res = call ptr @wasm_eh_try_catch(ptr %inner_exc)
  %ok = icmp eq ptr %inner_res, %inner_exc
  br i1 %ok, label %rethrow_outer, label %bad

rethrow_outer:
  call void @wasm_eh_throw(ptr %caught_outer)
  unreachable

bad:
  ret ptr null
}
