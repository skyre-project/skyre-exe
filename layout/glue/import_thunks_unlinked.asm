; import_thunks_unlinked.asm -- generated from the import table layout; ships with the builder.
; `jmp [IAT]` thunks of DLLs bound at run time (resolve_unlinked_imports in import_thunks.cpp)
EXTERN unl_slot_1417c92f0:QWORD
EXTERN unl_slot_1417c9330:QWORD
EXTERN unl_slot_1417c9328:QWORD
EXTERN unl_slot_1417c9320:QWORD
EXTERN unl_slot_1417c9318:QWORD
EXTERN unl_slot_1417c9310:QWORD
EXTERN unl_slot_1417c9308:QWORD
EXTERN unl_slot_1417c9300:QWORD
EXTERN unl_slot_1417c92f8:QWORD
_TEXT SEGMENT
PUBLIC unl_thunk_1415a9c72
unl_thunk_1415a9c72 PROC
    jmp qword ptr [unl_slot_1417c92f0]
unl_thunk_1415a9c72 ENDP
PUBLIC unl_thunk_1415a9c78
unl_thunk_1415a9c78 PROC
    jmp qword ptr [unl_slot_1417c9330]
unl_thunk_1415a9c78 ENDP
PUBLIC unl_thunk_1415a9c7e
unl_thunk_1415a9c7e PROC
    jmp qword ptr [unl_slot_1417c9328]
unl_thunk_1415a9c7e ENDP
PUBLIC unl_thunk_1415a9c84
unl_thunk_1415a9c84 PROC
    jmp qword ptr [unl_slot_1417c9320]
unl_thunk_1415a9c84 ENDP
PUBLIC unl_thunk_1415a9c8a
unl_thunk_1415a9c8a PROC
    jmp qword ptr [unl_slot_1417c9318]
unl_thunk_1415a9c8a ENDP
PUBLIC unl_thunk_1415a9c90
unl_thunk_1415a9c90 PROC
    jmp qword ptr [unl_slot_1417c9310]
unl_thunk_1415a9c90 ENDP
PUBLIC unl_thunk_1415a9c96
unl_thunk_1415a9c96 PROC
    jmp qword ptr [unl_slot_1417c9308]
unl_thunk_1415a9c96 ENDP
PUBLIC unl_thunk_1415a9c9c
unl_thunk_1415a9c9c PROC
    jmp qword ptr [unl_slot_1417c9300]
unl_thunk_1415a9c9c ENDP
PUBLIC unl_thunk_1415a9ca2
unl_thunk_1415a9ca2 PROC
    jmp qword ptr [unl_slot_1417c92f8]
unl_thunk_1415a9ca2 ENDP
_TEXT ENDS
END
