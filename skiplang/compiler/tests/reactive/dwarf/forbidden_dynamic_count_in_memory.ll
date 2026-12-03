target triple = "aarch64-unknown-linux-gnu"

define i64 @f(ptr %arr, ptr %str, i64 %a, double %b, ptr %obj) noinline !dbg !10 {
  %arr.addr = alloca ptr, align 8
  store ptr %arr, ptr %arr.addr
    #dbg_declare(ptr %arr.addr, !31, !DIExpression(), !40)
    #dbg_value(ptr %arr, !34, !DIExpression(DW_OP_constu, 16, DW_OP_minus, DW_OP_stack_value), !40)
    #dbg_value(ptr %str, !32, !DIExpression(), !40)
  %r = add i64 %a, 1, !dbg !40
  ret i64 %r, !dbg !41
}

!llvm.dbg.cu = !{!0}
!llvm.module.flags = !{!1, !2}
!0 = distinct !DICompileUnit(language: DW_LANG_C99, file: !3, producer: "skc", isOptimized: false, emissionKind: FullDebug)
!1 = !{i32 7, !"Dwarf Version", i32 5}
!2 = !{i32 2, !"Debug Info Version", i32 3}
!3 = !DIFile(filename: "t.sk", directory: ".")
!10 = distinct !DISubprogram(name: "f", linkageName: "f", scope: !3, file: !3, line: 1, type: !11, unit: !0, spFlags: DISPFlagDefinition, retainedNodes: !{!31, !32, !34})
!11 = !DISubroutineType(types: !{!20})
!20 = !DIBasicType(name: "Int", size: 64, encoding: DW_ATE_signed)
!21 = !DIBasicType(name: "UInt32", size: 32, encoding: DW_ATE_unsigned)
!23 = !DIBasicType(name: "Char", size: 8, encoding: DW_ATE_UTF)
; E2: dynamic array, variable in memory
!22 = !DICompositeType(tag: DW_TAG_array_type, name: "Array<Int>", baseType: !20, dataLocation: !DIExpression(DW_OP_push_object_address, DW_OP_deref), elements: !{!24})
!24 = !DISubrange(count: !DIExpression(DW_OP_push_object_address, DW_OP_deref, DW_OP_constu, 12, DW_OP_minus, DW_OP_deref_size, 4))
; String as pointer to UTF8 char (nul-terminated)
!25 = !DIDerivedType(tag: DW_TAG_pointer_type, name: "String", baseType: !23, size: 64)
; E1: header struct with flexible array
!60 = !DICompositeType(tag: DW_TAG_structure_type, name: "Array<Int>", size: 128, elements: !{!61, !62, !63, !64})
!61 = !DIDerivedType(tag: DW_TAG_member, name: "_pad", baseType: !21, size: 32, offset: 0, flags: DIFlagArtificial)
!62 = !DIDerivedType(tag: DW_TAG_member, name: "length", baseType: !21, size: 32, offset: 32)
!63 = !DIDerivedType(tag: DW_TAG_member, name: "_vtable", baseType: !65, size: 64, offset: 64, flags: DIFlagArtificial)
!64 = !DIDerivedType(tag: DW_TAG_member, name: "data", baseType: !66, offset: 128)
!65 = !DIDerivedType(tag: DW_TAG_pointer_type, baseType: null, size: 64)
!66 = !DICompositeType(tag: DW_TAG_array_type, baseType: !20, elements: !{!67})
!67 = !DISubrange(count: -1)
!68 = !DIDerivedType(tag: DW_TAG_pointer_type, baseType: !60, size: 64)
!31 = !DILocalVariable(name: "arr", arg: 1, scope: !10, file: !3, line: 1, type: !22)
!32 = !DILocalVariable(name: "s", arg: 2, scope: !10, file: !3, line: 1, type: !25)
!34 = !DILocalVariable(name: "arrh", scope: !10, file: !3, line: 1, type: !68)
!40 = !DILocation(line: 2, column: 3, scope: !10)
!41 = !DILocation(line: 3, column: 3, scope: !10)
