target triple = "aarch64-unknown-linux-gnu"

define i64 @f(ptr %arr, ptr %str, i64 %a, double %b, ptr %obj) noinline !dbg !10 {
  %h = getelementptr i8, ptr %arr, i64 -16
    #dbg_value(ptr %arr, !34, !DIExpression(DW_OP_constu, 16, DW_OP_minus, DW_OP_stack_value), !40)
    #dbg_value(ptr %obj, !36, !DIExpression(), !40)
    #dbg_value(ptr %arr, !35, !DIExpression(DW_OP_constu, 12, DW_OP_minus, DW_OP_deref_size, 4, DW_OP_stack_value), !40)
    #dbg_value(ptr %arr, !31, !DIExpression(), !40)
  %r = add i64 %a, 1, !dbg !40
  notail call void (...) @llvm.fake.use(ptr %arr), !dbg !41
  notail call void (...) @llvm.fake.use(ptr %obj), !dbg !41
  ret i64 %r, !dbg !41
}

!llvm.dbg.cu = !{!0}
!llvm.module.flags = !{!1, !2}
!0 = distinct !DICompileUnit(language: DW_LANG_C99, file: !3, producer: "skc", isOptimized: false, emissionKind: FullDebug)
!1 = !{i32 7, !"Dwarf Version", i32 5}
!2 = !{i32 2, !"Debug Info Version", i32 3}
!3 = !DIFile(filename: "t.sk", directory: ".")
!10 = distinct !DISubprogram(name: "f", linkageName: "f", scope: !3, file: !3, line: 1, type: !11, unit: !0, spFlags: DISPFlagDefinition, retainedNodes: !{!31, !34, !35, !36})
!11 = !DISubroutineType(types: !{!20})
!20 = !DIBasicType(name: "Int", size: 64, encoding: DW_ATE_signed)
!21 = !DIBasicType(name: "UInt32", size: 32, encoding: DW_ATE_unsigned)
; VLA style: count refers to an artificial variable
!22 = !DICompositeType(tag: DW_TAG_array_type, name: "Array<Int>", baseType: !20, elements: !{!24})
!24 = !DISubrange(count: !35)
!30 = !DIDerivedType(tag: DW_TAG_pointer_type, baseType: !22, size: 64)
!60 = !DICompositeType(tag: DW_TAG_structure_type, name: "ArrayHeader<Int>", size: 128, elements: !{!61, !62, !63, !64})
!61 = !DIDerivedType(tag: DW_TAG_member, name: "_pad", baseType: !21, size: 32, offset: 0, flags: DIFlagArtificial)
!62 = !DIDerivedType(tag: DW_TAG_member, name: "length", baseType: !21, size: 32, offset: 32)
!63 = !DIDerivedType(tag: DW_TAG_member, name: "_vtable", baseType: !65, size: 64, offset: 64, flags: DIFlagArtificial)
!64 = !DIDerivedType(tag: DW_TAG_member, name: "data", baseType: !66, offset: 128)
!65 = !DIDerivedType(tag: DW_TAG_pointer_type, baseType: null, size: 64)
!66 = !DICompositeType(tag: DW_TAG_array_type, baseType: !20, elements: !{!67})
!67 = !DISubrange(count: -1)
!68 = !DIDerivedType(tag: DW_TAG_pointer_type, baseType: !60, size: 64)
!31 = !DILocalVariable(name: "arr", arg: 1, scope: !10, file: !3, line: 1, type: !30)
!34 = !DILocalVariable(name: "arrh", scope: !10, file: !3, line: 1, type: !68)
!35 = !DILocalVariable(name: "__arr_len", scope: !10, file: !3, line: 1, type: !20, flags: DIFlagArtificial)
!40 = !DILocation(line: 2, column: 3, scope: !10)
!41 = !DILocation(line: 3, column: 3, scope: !10)
!50 = !DICompositeType(tag: DW_TAG_structure_type, name: "Foo<Int>", size: 128, elements: !{!53, !54})
!53 = !DIDerivedType(tag: DW_TAG_member, name: "x", baseType: !20, size: 64, offset: 0)
!54 = !DIDerivedType(tag: DW_TAG_member, name: "y", baseType: !55, size: 64, offset: 64)
!55 = !DIBasicType(name: "Float", size: 64, encoding: DW_ATE_float)
!52 = !DIDerivedType(tag: DW_TAG_pointer_type, baseType: !50, size: 64)
!36 = !DILocalVariable(name: "obj", scope: !10, file: !3, line: 1, type: !52)
declare void @llvm.fake.use(...)
