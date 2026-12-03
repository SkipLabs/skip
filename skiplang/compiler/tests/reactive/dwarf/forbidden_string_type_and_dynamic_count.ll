target triple = "aarch64-unknown-linux-gnu"

define i64 @f(ptr %arr, ptr %str, i64 %a, double %b, ptr %obj) noinline !dbg !10 {
    #dbg_value(i64 %a, !30, !DIExpression(DW_OP_LLVM_fragment, 0, 64), !40)
    #dbg_value(double %b, !30, !DIExpression(DW_OP_LLVM_fragment, 64, 64), !40)
    #dbg_value(ptr %arr, !31, !DIExpression(), !40)
    #dbg_value(ptr %str, !32, !DIExpression(), !40)
    #dbg_value(ptr %obj, !33, !DIExpression(), !40)
  %r = add i64 %a, 1, !dbg !40
  ret i64 %r, !dbg !41
}

!llvm.dbg.cu = !{!0}
!llvm.module.flags = !{!1, !2}
!0 = distinct !DICompileUnit(language: DW_LANG_C99, file: !3, producer: "skc", isOptimized: true, emissionKind: FullDebug)
!1 = !{i32 7, !"Dwarf Version", i32 5}
!2 = !{i32 2, !"Debug Info Version", i32 3}
!3 = !DIFile(filename: "t.sk", directory: ".")
!10 = distinct !DISubprogram(name: "f", linkageName: "f", scope: !3, file: !3, line: 1, type: !11, unit: !0, spFlags: DISPFlagDefinition | DISPFlagOptimized, retainedNodes: !{!30, !31, !32, !33})
!11 = !DISubroutineType(types: !{!20, !22, !25, !20, !21, !52})
!20 = !DIBasicType(name: "Int", size: 64, encoding: DW_ATE_signed)
!21 = !DIBasicType(name: "Float", size: 64, encoding: DW_ATE_float)
!23 = !DIBasicType(name: "Char", size: 8, encoding: DW_ATE_UTF)
!22 = !DICompositeType(tag: DW_TAG_array_type, name: "Array<Int>", baseType: !20, dataLocation: !DIExpression(DW_OP_push_object_address, DW_OP_deref), elements: !{!24})
!24 = !DISubrange(count: !DIExpression(DW_OP_push_object_address, DW_OP_deref, DW_OP_constu, 12, DW_OP_minus, DW_OP_deref_size, 4))
!25 = !DIStringType(name: "String", stringLengthExpression: !DIExpression(DW_OP_push_object_address, DW_OP_deref, DW_OP_constu, 4, DW_OP_minus, DW_OP_deref_size, 4), stringLocationExpression: !DIExpression(DW_OP_push_object_address, DW_OP_deref), size: 64)
!26 = !DICompositeType(tag: DW_TAG_structure_type, name: "Pair", size: 128, elements: !{!27, !28})
!27 = !DIDerivedType(tag: DW_TAG_member, name: "a", baseType: !20, size: 64, offset: 0)
!28 = !DIDerivedType(tag: DW_TAG_member, name: "b", baseType: !21, size: 64, offset: 64)
!50 = !DICompositeType(tag: DW_TAG_structure_type, name: "Foo<Int>", size: 128, elements: !{!53, !54})
!53 = !DIDerivedType(tag: DW_TAG_member, name: "x", baseType: !20, size: 64, offset: 0)
!54 = !DIDerivedType(tag: DW_TAG_member, name: "y", baseType: !21, size: 64, offset: 64)
!52 = !DIDerivedType(tag: DW_TAG_pointer_type, baseType: !50, size: 64)
!30 = !DILocalVariable(name: "p", scope: !10, file: !3, line: 1, type: !26)
!31 = !DILocalVariable(name: "arr", arg: 1, scope: !10, file: !3, line: 1, type: !22)
!32 = !DILocalVariable(name: "s", arg: 2, scope: !10, file: !3, line: 1, type: !25)
!33 = !DILocalVariable(name: "obj", arg: 5, scope: !10, file: !3, line: 1, type: !52)
!40 = !DILocation(line: 2, column: 3, scope: !10)
!41 = !DILocation(line: 3, column: 3, scope: !10)
